#ifndef COMPAT_REPORT_H
#define COMPAT_REPORT_H
#include "rm.h"
#include <class/cl2080.h>
#include <ctrl/ctrl0080/ctrl0080gpu.h>
#include <ctrl/ctrl2080/ctrl2080gpu.h>
#include <ctrl/ctrl2080/ctrl2080mc.h>

struct gpu_info {
    NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS classes;
    NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS engines;
    NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS arch;
};

void report_gpu(const struct rm_device *rm, struct gpu_info *info, bool details);
#endif
