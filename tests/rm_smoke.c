#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "rm/channel.h"
#include "rm/device.h"
#include "rm/memory.h"
#include "rm/profile.h"
#include "rm/transport.h"

static const char *profile_kind_name(enum rm_profile_kind kind)
{
    switch (kind) {
    case RM_PROFILE_KEPLER:
        return "Kepler";
    case RM_PROFILE_PASCAL:
        return "Pascal";
    case RM_PROFILE_AMPERE:
        return "Ampere";
    case RM_PROFILE_BLACKWELL:
        return "Blackwell";
    case RM_PROFILE_NONE:
    default:
        return "none";
    }
}

static const char *branch_name(enum rm_branch_family family)
{
    switch (family) {
    case RM_BRANCH_470:
        return "R470";
    case RM_BRANCH_580:
        return "R580";
    case RM_BRANCH_610:
        return "R610";
    case RM_BRANCH_NONE:
    default:
        return "unknown";
    }
}

static void print_profile(const rm_device *dev)
{
    const rm_profile *profile = &dev->profile;
    printf("  driver: %u (%s), branch %s\n", dev->driver.major,
           dev->driver.string, branch_name(rm_branch_family(dev->driver.major)));
    printf("  profile: %s, fifo=%#x usermode=%#x decoder=%#x engine=%u\n",
           profile_kind_name(profile->kind), profile->fifo, profile->usermode,
           profile->decoder, profile->engine);
    printf("  copy=%#x reconstruction=%#x virtual_ranges=%s\n",
           profile->copy_class, profile->reconstruction_class,
           profile->virtual_ranges ? "yes" : "no");
    printf("  suite=%#x video: native_nv12=%u vp9_ext=%u intra_top=%u "
           "scratch_4dc=%u wide_addr=%u extended=%u vp9_parser=%u\n",
           (uint32_t)profile->suite, (uint32_t)profile->video.native_nv12,
           (uint32_t)profile->video.vp9_extension,
           (uint32_t)profile->video.intra_top,
           (uint32_t)profile->video.scratch_4dc,
           (uint32_t)profile->video.wide_addresses,
           (uint32_t)profile->video.extended_setup,
           (uint32_t)profile->video.vp9_firmware_parser);
    printf("  backend: abi=%s channel=%s\n",
           dev->backend.abi ? dev->backend.abi->name : "none",
           dev->backend.channel ? dev->backend.channel->name : "none");
}

static int test_memory(rm_device *dev)
{
    enum { MEMORY_BYTES = 0x4000 };
    rm_memory *memory = NULL;
    rm_cpu_mapping cpu = {0};

    int rc = rm_memory_alloc(dev, RM_MEMORY_LOCAL, MEMORY_BYTES, 0x1000,
                             RM_MEMORY_MAP_REQUIRED, &memory);
    if (rc) {
        fprintf(stderr, "  memory alloc failed: %s\n", rm_error_string(rc));
        return rc;
    }
    rc = rm_memory_cpu_map(memory, 0, MEMORY_BYTES, &cpu);
    if (rc) {
        fprintf(stderr, "  memory cpu map failed: %s\n", rm_error_string(rc));
        rm_memory_unref(memory);
        return rc;
    }

    uint8_t *bytes = cpu.ptr;
    for (size_t i = 0; i < MEMORY_BYTES; ++i) {
        bytes[i] = (uint8_t)(i * 37u + 11u);
    }
    bool match = true;
    for (size_t i = 0; i < MEMORY_BYTES; ++i) {
        if (bytes[i] != (uint8_t)(i * 37u + 11u)) {
            fprintf(stderr, "  memory mismatch at offset %#zx: got %#x\n",
                    i, bytes[i]);
            match = false;
            break;
        }
    }
    if (!match) {
        rc = -EIO;
    }

    rm_memory_cpu_unmap(memory, &cpu);
    rm_memory_unref(memory);
    if (!rc) {
        printf("  memory: wrote and read back %zu bytes via CPU mapping\n",
               (size_t)MEMORY_BYTES);
    }
    return rc;
}

static int open_and_test(const rm_inventory *inventory,
                         const rm_card_info *card)
{
    printf("card %zu: gpu_id=%#x minor=%u pci %04x:%02x:%02x.%u\n",
           (size_t)(card - inventory->cards), card->gpu_id,
           card->minor_number, card->pci.domain, card->pci.bus,
           card->pci.slot, card->pci.function);

    rm_device *dev = NULL;
    int rc = rm_open(&dev, inventory, card);
    if (rc) {
        fprintf(stderr, "  open failed: %s\n", rm_error_string(rc));
        return rc;
    }
    print_profile(dev);
    rc = test_memory(dev);
    rm_close(dev);
    return rc;
}

int main(void)
{
    rm_inventory inventory = {0};
    int rc = rm_query_cards(&inventory);
    if (rc) {
        fprintf(stderr, "rm_query_cards failed: %s\n", rm_error_string(rc));
        return 1;
    }
    if (!inventory.count) {
        printf("no NVIDIA cards found\n");
        return 0;
    }

    int failures = 0;
    for (size_t i = 0; i < inventory.count; ++i) {
        if (open_and_test(&inventory, &inventory.cards[i])) {
            ++failures;
        }
    }
    printf("%zu card(s), %d failure(s)\n", inventory.count, failures);
    return failures ? 1 : 0;
}
