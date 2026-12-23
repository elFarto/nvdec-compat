#include "backend.h"

#include <errno.h>
#include <stddef.h>

#include "channel.h"
#include "profile.h"
#include "transport.h"

enum {
   PUSHBUFFER_VIRTUAL_BYTES = 0x1500,
   PUSHBUFFER_VIRTUAL_ALIGNMENT = 0x2000,
   KEPLER_DECODER_WATCHDOG = 0x13ffffff,
   KEPLER_RECONSTRUCTION_WATCHDOG = 0x0effffff,
};

static const rm_channel_ops kepler = {
    .name = "Kepler",
    .doorbell = false,
    .use_virtual_range = false,
    .host_semaphore = NV_SEM_METHOD_C06F,
    .decoder_watchdog = KEPLER_DECODER_WATCHDOG,
    .reconstruction_watchdog = KEPLER_RECONSTRUCTION_WATCHDOG,
};

static const rm_channel_ops pascal = {
    .name = "Pascal",
    .doorbell = false,
    .use_virtual_range = true,
    .virtual_range_bytes = PUSHBUFFER_VIRTUAL_BYTES,
    .virtual_range_alignment = PUSHBUFFER_VIRTUAL_ALIGNMENT,
    .host_semaphore = NV_SEM_METHOD_C06F,
};

static const rm_channel_ops volta = {
    .name = "Volta",
    .doorbell = true,
    .use_virtual_range = true,
    .virtual_range_bytes = PUSHBUFFER_VIRTUAL_BYTES,
    .virtual_range_alignment = PUSHBUFFER_VIRTUAL_ALIGNMENT,
    .host_semaphore = NV_SEM_METHOD_CA6F,
};

static const rm_channel_ops turing = {
    .name = "Turing",
    .doorbell = true,
    .use_virtual_range = true,
    .virtual_range_bytes = PUSHBUFFER_VIRTUAL_BYTES,
    .virtual_range_alignment = PUSHBUFFER_VIRTUAL_ALIGNMENT,
    .host_semaphore = NV_SEM_METHOD_CA6F,
};

static const rm_channel_ops ampere = {
    .name = "Ampere",
    .doorbell = true,
    .use_virtual_range = true,
    .virtual_range_bytes = PUSHBUFFER_VIRTUAL_BYTES,
    .virtual_range_alignment = PUSHBUFFER_VIRTUAL_ALIGNMENT,
    .host_semaphore = NV_SEM_METHOD_CA6F,
};

static const rm_channel_ops hopper = {
    .name = "Hopper",
    .doorbell = true,
    .use_virtual_range = true,
    .virtual_range_bytes = PUSHBUFFER_VIRTUAL_BYTES,
    .virtual_range_alignment = PUSHBUFFER_VIRTUAL_ALIGNMENT,
    .host_semaphore = NV_SEM_METHOD_CA6F,
};

static const rm_channel_ops blackwell = {
    .name = "Blackwell",
    .doorbell = true,
    .use_virtual_range = true,
    .virtual_range_bytes = PUSHBUFFER_VIRTUAL_BYTES,
    .virtual_range_alignment = PUSHBUFFER_VIRTUAL_ALIGNMENT,
    .host_semaphore = NV_SEM_METHOD_CA6F,
};

const rm_channel_ops* rm_channel_ops_select(enum rm_profile_kind kind) {
   switch (kind) {
      case RM_PROFILE_KEPLER:
         return &kepler;
      case RM_PROFILE_PASCAL:
         return &pascal;
      case RM_PROFILE_VOLTA:
         return &volta;
      case RM_PROFILE_TURING:
         return &turing;
      case RM_PROFILE_AMPERE:
         return &ampere;
      case RM_PROFILE_HOPPER:
         return &hopper;
      case RM_PROFILE_BLACKWELL:
         return &blackwell;
      default:
         return NULL;
   }
}

int rm_backend_select(uint32_t branch, const rm_profile* profile, rm_backend* out) {
   if (!profile || !out) {
      return -EINVAL;
   }
   const rm_abi_ops* abi = rm_abi_select(branch);
   if (!abi) {
      return -ENOTSUP;
   }
   const rm_channel_ops* channel = rm_channel_ops_select(profile->kind);
   if (!channel) {
      return -ENOTSUP;
   }
   out->abi = abi;
   out->channel = channel;
   return 0;
}
