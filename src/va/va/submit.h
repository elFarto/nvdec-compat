#ifndef NV_VA_SUBMIT_H
#define NV_VA_SUBMIT_H

#include "context.h"

VAStatus nv_va_submit_picture(nv_va_context* ctx, const nv_picture* pic);
/* Retire a queued job if its completion fence is ready; safe if already retired. */
int nv_va_retire_job(nv_driver* drv, uint64_t job_id);

#endif
