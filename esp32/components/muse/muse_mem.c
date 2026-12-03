/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#include "muse_mem.h"
#include <stdatomic.h>

#if MUSE_LOW_MEM
static atomic_int s_owner;
#endif

bool muse_resource_acquire(muse_resource_t owner)
{
#if MUSE_LOW_MEM
    int expected = 0;
    return atomic_compare_exchange_strong_explicit(&s_owner, &expected, owner,
                                                  memory_order_acq_rel, memory_order_acquire);
#else
    (void)owner;
    return true;
#endif
}

void muse_resource_release(muse_resource_t owner)
{
#if MUSE_LOW_MEM
    int expected = owner;
    atomic_compare_exchange_strong_explicit(&s_owner, &expected, 0,
                                           memory_order_acq_rel, memory_order_acquire);
#else
    (void)owner;
#endif
}

bool muse_resource_owned(muse_resource_t owner)
{
#if MUSE_LOW_MEM
    return atomic_load_explicit(&s_owner, memory_order_acquire) == (int)owner;
#else
    (void)owner;
    return false;
#endif
}
