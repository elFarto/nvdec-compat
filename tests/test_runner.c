#include "../src/compat/test_runner.h"

#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static struct test_result worker(void *arg)
{
    int action = *(int *)arg;
    if (action == 1)
        raise(SIGSEGV);
    if (action == 2)
        for (;;)
            pause();
    if (action == 3)
        _exit(0);
    if (action == 4)
        return (struct test_result){ .status = TEST_SKIP };
    *(int *)arg = 99;
    return (struct test_result){ .status = TEST_PASS, .frames = 12 };
}

int main(void)
{
    struct test_counts counts = {0};
    for (int action = 1; action <= 5; ++action) {
        struct test_result result = run_isolated("runner test", 1, worker, &action);
        assert(action != 99);
        count_result(&counts, result);
    }
    assert(counts.failed == 3 && counts.skipped == 1 && counts.passed == 1 && counts.frames == 12);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    assert(!strcmp(summary_status(0, 0, 0), "UNTESTED"));
    assert(!strcmp(summary_status(0, 0, 26), "UNTESTED"));
    assert(!strcmp(summary_status(0, 1, 26), "FAIL"));
    assert(!strcmp(summary_status(1, 0, 25), "PARTIAL"));
    assert(!strcmp(summary_status(26, 0, 0), "PASS"));
}
