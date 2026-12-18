#ifndef COMPAT_TEST_RUNNER_H
#define COMPAT_TEST_RUNNER_H

enum test_status { TEST_PASS, TEST_FAIL, TEST_SKIP };

struct dma_stats {
    unsigned formats, exported, imported, rejected, skipped;
};

struct test_result {
    enum test_status status;
    unsigned frames;
    struct dma_stats dma;
};

struct test_counts {
    unsigned passed, failed, skipped, frames;
};

typedef struct test_result (*test_fn)(void *context);
struct test_result run_isolated(const char *name, unsigned timeout, test_fn fn, void *context);
void count_result(struct test_counts *counts, struct test_result result);
const char *summary_status(unsigned passed, unsigned failed, unsigned skipped);

#endif
