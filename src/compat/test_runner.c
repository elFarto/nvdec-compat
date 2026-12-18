#include "test_runner.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int wait_for_child(pid_t child, unsigned seconds, int *status)
{
    struct timespec end, now;
    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_sec += seconds;
    for (;;) {
        pid_t pid = waitpid(child, status, WNOHANG);
        if (pid == child)
            return 0;
        if (pid < 0 && errno != EINTR)
            return errno;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > end.tv_sec || (now.tv_sec == end.tv_sec && now.tv_nsec >= end.tv_nsec))
            return ETIMEDOUT;
        nanosleep(&(struct timespec){ .tv_nsec = 10000000 }, NULL);
    }
}

/* The parent stays single-threaded and never initializes EGL. Only accept
 * a complete result from a clean exit, including driver teardown. */
struct test_result run_isolated(const char *name, unsigned timeout, test_fn fn, void *context)
{
    const struct test_result failure = { .status = TEST_FAIL };
    int fds[2];
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK)) {
        printf("  %-22s FAIL pipe (%s)\n", name, strerror(errno));
        return failure;
    }
    fflush(NULL);
    pid_t parent = getpid();
    pid_t child = fork();
    if (!child) {
        close(fds[0]);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
            _exit(125);
        setrlimit(RLIMIT_CORE, &(struct rlimit){0});
        struct test_result result = fn(context);
        fflush(NULL);
        _exit(write(fds[1], &result, sizeof result) == sizeof result ? 0 : 125);
    }
    int error = errno;
    close(fds[1]);
    struct test_result result = failure;
    int status;
    if (child < 0) {
        printf("  %-22s FAIL fork (%s)\n", name, strerror(error));
    } else if ((error = wait_for_child(child, timeout, &status))) {
        if (error == ETIMEDOUT) {
            kill(child, SIGKILL);
            /* A task in an uninterruptible kernel wait may not exit immediately. */
            int pending = wait_for_child(child, 1, &status);
            printf("  %-22s FAIL timeout after %us%s\n", name, timeout,
                   pending ? " (worker still pending)" : "");
        } else {
            printf("  %-22s FAIL wait (%s)\n", name, strerror(error));
        }
    } else if (WIFSIGNALED(status)) {
        printf("  %-22s FAIL signal %d (%s)\n", name, WTERMSIG(status), strsignal(WTERMSIG(status)));
    } else if (WIFEXITED(status) && WEXITSTATUS(status)) {
        printf("  %-22s FAIL worker exit=%d\n", name, WEXITSTATUS(status));
    } else if (read(fds[0], &result, sizeof result) != sizeof result) {
        printf("  %-22s FAIL worker exited without result\n", name);
        result = failure;
    }
    close(fds[0]);
    return result;
}

void count_result(struct test_counts *counts, struct test_result result)
{
    if (result.status == TEST_SKIP)
        ++counts->skipped;
    else if (result.status == TEST_PASS) {
        ++counts->passed;
        counts->frames += result.frames;
    } else
        ++counts->failed;
}

const char *summary_status(unsigned passed, unsigned failed, unsigned skipped)
{
    if (failed)
        return "FAIL";
    if (!passed)
        return "UNTESTED";
    return skipped ? "PARTIAL" : "PASS";
}
