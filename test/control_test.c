// Unit tests for the --control protocol, run by `dune test`. They drive
// mperf's control functions over pipes, so they need no root.

#define MPERF_TEST
#include "../mperf.c"
#undef main

// The number of checks that failed.
static int failures = 0;

// Report `cond` with its line if it is false, and carry on.
#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stdout, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

// A control channel reading from a pipe, with an ack pipe when `with_ack`.
typedef struct {
    control_t c;
    int in;   // write end of the control pipe
    int ack;  // read end of the ack pipe, -1 without one
} channel_t;

// Open a channel. The ack pipe does not block, so acks() can find it empty.
static channel_t channel_open(bool with_ack) {
    int ctl[2], ack[2] = { -1, -1 };
    if (pipe(ctl) != 0 || (with_ack && pipe(ack) != 0)) {
        perror("pipe");
        exit(2);
    }
    if (with_ack) fcntl(ack[0], F_SETFL, O_NONBLOCK);
    return (channel_t){
        .c = { .ctl_fd = ctl[0], .ack_fd = ack[1] },
        .in = ctl[1],
        .ack = ack[0],
    };
}

// Close every descriptor the channel still has open.
static void channel_close(channel_t *ch) {
    if (ch->c.ctl_fd >= 0) close(ch->c.ctl_fd);
    if (ch->c.ack_fd >= 0) close(ch->c.ack_fd);
    if (ch->in >= 0) close(ch->in);
    if (ch->ack >= 0) close(ch->ack);
}

// Write `n` bytes to the control pipe, as a controller would.
static void send_bytes(channel_t *ch, const char *s, usize n) {
    if (write(ch->in, s, n) != (ssize_t)n) {
        perror("write");
        exit(2);
    }
}

// Write a string to the control pipe, without its NUL.
static void send_str(channel_t *ch, const char *s) {
    send_bytes(ch, s, strlen(s));
}

// The acks written since the last call, each "ack\n" and a NUL as perf sends,
// or -1 for anything else.
static int acks(channel_t *ch) {
    char buf[256];
    ssize_t n = read(ch->ack, buf, sizeof(buf));
    if (n <= 0) return 0;
    int count = 0;
    for (ssize_t i = 0; i + 5 <= n; i += 5)
        if (memcmp(buf + i, "ack\n", 5) == 0) count++;
    return n % 5 == 0 ? count : -1;
}

// Commands are matched by prefix, and case matters.
static void test_parse(void) {
    CHECK(control_parse("enable") == CTL_ENABLE);
    CHECK(control_parse("enable cycles") == CTL_ENABLE);
    CHECK(control_parse("disable") == CTL_DISABLE);
    CHECK(control_parse("snapshot") == CTL_SNAPSHOT);
    CHECK(control_parse("evlist") == CTL_EVLIST);
    CHECK(control_parse("stop") == CTL_STOP);
    CHECK(control_parse("ping") == CTL_PING);
    CHECK(control_parse("frobnicate") == CTL_UNSUPPORTED);
    CHECK(control_parse("") == CTL_UNSUPPORTED);
    CHECK(control_parse("Enable") == CTL_UNSUPPORTED);
}

// Lines are split the way perf splits them.
static void test_lines(void) {
    channel_t ch = channel_open(false);
    char line[CONTROL_LINE_MAX];

    // Nothing pending.
    CHECK(control_next(&ch.c, false, line) == 0);

    // Several lines in one write, ended by '\n' or by '\0' as perf allows.
    send_bytes(&ch, "enable\ndisable\0ping\n", 20);
    CHECK(control_next(&ch.c, false, line) == 1 && strcmp(line, "enable") == 0);
    CHECK(control_next(&ch.c, false, line) == 1 && strcmp(line, "disable") == 0);
    CHECK(control_next(&ch.c, false, line) == 1 && strcmp(line, "ping") == 0);
    CHECK(control_next(&ch.c, false, line) == 0);

    // Empty lines are skipped.
    send_str(&ch, "\n\nstop\n");
    CHECK(control_next(&ch.c, false, line) == 1 && strcmp(line, "stop") == 0);

    // An unterminated line is a command once nothing more is pending, so
    // `echo -n enable > ctl` works.
    send_str(&ch, "enable");
    CHECK(control_next(&ch.c, true, line) == 1 && strcmp(line, "enable") == 0);
    CHECK(control_next(&ch.c, false, line) == 0);

    channel_close(&ch);
}

// A line too long for any command is dropped whole, even across reads, and
// the next command still arrives.
static void test_overlong(void) {
    channel_t ch = channel_open(false);
    char line[CONTROL_LINE_MAX];
    char big[3 * CONTROL_LINE_MAX];
    memset(big, 'x', sizeof(big));

    send_bytes(&ch, big, sizeof(big));
    send_str(&ch, "\nping\n");
    CHECK(control_next(&ch.c, false, line) == 1 && strcmp(line, "ping") == 0);
    CHECK(!ch.c.discarding);

    channel_close(&ch);
}

// What is buffered is still read after the writer closes.
static void test_close(void) {
    channel_t ch = channel_open(false);
    char line[CONTROL_LINE_MAX];

    // A last unterminated line still counts when the writer closes.
    send_str(&ch, "ping\ndisable");
    close(ch.in);
    ch.in = -1;
    CHECK(control_next(&ch.c, true, line) == 1 && strcmp(line, "ping") == 0);
    CHECK(control_next(&ch.c, true, line) == 1 && strcmp(line, "disable") == 0);
    CHECK(control_next(&ch.c, true, line) == -1);
    CHECK(ch.c.ctl_fd == -1);

    channel_close(&ch);
}

// Which commands are acknowledged.
static void test_acks(void) {
    channel_t ch = channel_open(true);

    // Every command perf recognises is acknowledged, except snapshot.
    CHECK(control_handle(&ch.c, "ping") == CTL_PING);
    CHECK(acks(&ch) == 1);
    CHECK(control_handle(&ch.c, "evlist") == CTL_EVLIST);
    CHECK(control_handle(&ch.c, "stop") == CTL_STOP);
    CHECK(control_handle(&ch.c, "disable") == CTL_DISABLE);
    CHECK(acks(&ch) == 3);
    CHECK(control_handle(&ch.c, "snapshot") == CTL_SNAPSHOT);
    CHECK(control_handle(&ch.c, "frobnicate") == CTL_UNSUPPORTED);
    CHECK(acks(&ch) == 0);

    // No ack channel, nothing to write.
    control_t none = { .ctl_fd = -1, .ack_fd = -1 };
    CHECK(control_handle(&none, "ping") == CTL_PING);

    channel_close(&ch);
}

// Waiting for "enable" before counting starts.
static void test_wait_enable(void) {
    // Commands before "enable" are answered, "enable" itself is not, because
    // it is acknowledged once counting starts.
    channel_t ch = channel_open(true);
    send_str(&ch, "ping\nevlist\nenable cycles\nping\n");
    CHECK(control_wait_enable(&ch.c));
    CHECK(acks(&ch) == 2);
    char line[CONTROL_LINE_MAX];
    CHECK(control_next(&ch.c, false, line) == 1 && strcmp(line, "ping") == 0);
    channel_close(&ch);

    // The channel closing first is an error.
    ch = channel_open(true);
    send_str(&ch, "ping\n");
    close(ch.in);
    ch.in = -1;
    CHECK(!control_wait_enable(&ch.c));
    CHECK(acks(&ch) == 1);
    channel_close(&ch);
}

// Opening the channels a --control spec names.
static void test_spec(void) {
    control_t c;
    int p[2];
    if (pipe(p) != 0) exit(2);
    char spec[2 * PATH_MAX + 16];

    snprintf(spec, sizeof(spec), "fd:%d,%d", p[0], p[1]);
    CHECK(parse_control(spec, &c) && c.ctl_fd == p[0] && c.ack_fd == p[1]);

    snprintf(spec, sizeof(spec), "fd:%d", p[0]);
    CHECK(parse_control(spec, &c) && c.ctl_fd == p[0] && c.ack_fd == -1);

    CHECK(!parse_control("pipe:ctl", &c));
    CHECK(!parse_control("fd:", &c));
    CHECK(!parse_control("fd:-1", &c));
    CHECK(!parse_control("fd:2147483647", &c));

    // fifo: opens the named fifos.
    const char *tmp = getenv("TMPDIR");
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/mperf-control-test.XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(dir)) exit(2);
    char ctl[PATH_MAX], ack[PATH_MAX];
    snprintf(ctl, sizeof(ctl), "%s/ctl", dir);
    snprintf(ack, sizeof(ack), "%s/ack", dir);
    if (mkfifo(ctl, 0600) != 0 || mkfifo(ack, 0600) != 0) exit(2);
    int ack_reader = open(ack, O_RDONLY | O_NONBLOCK);  // so the ack opens
    snprintf(spec, sizeof(spec), "fifo:%s,%s", ctl, ack);
    CHECK(parse_control(spec, &c) && c.ctl_fd >= 0 && c.ack_fd >= 0);
    close(c.ctl_fd);
    close(c.ack_fd);
    close(ack_reader);

    snprintf(spec, sizeof(spec), "fifo:%s/missing", dir);
    CHECK(!parse_control(spec, &c));

    unlink(ctl);
    unlink(ack);
    rmdir(dir);
    close(p[0]);
    close(p[1]);
}

// Run every test, failing if any check did.
int main(void) {
    // The functions under test warn on stderr, which is expected here.
    if (!freopen("/dev/null", "w", stderr)) return 2;
    signal(SIGPIPE, SIG_IGN);
    alarm(10);  // a regression in a blocking read fails rather than hangs

    test_parse();
    test_lines();
    test_overlong();
    test_close();
    test_acks();
    test_wait_enable();
    test_spec();

    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    return 0;
}
