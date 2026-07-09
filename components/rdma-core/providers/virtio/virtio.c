/*
 * Copyright (c) 2021 Bytedance Inc. All rights reserved.
 *
 * Authors: Junji Wei <weijunji@bytedance.com>
 *
 * This software is available to you under a choice of one of two
 * licenses.  You may choose to be licensed under the terms of the GNU
 * General Public License (GPL) Version 2, available from the file
 * COPYING in the main directory of this source tree, or the
 * OpenIB.org BSD license below:
 *
 *     Redistribution and use in source and binary forms, with or
 *     without modification, are permitted provided that the following
 *     conditions are met:
 *
 *	- Redistributions of source code must retain the above
 *	  copyright notice, this list of conditions and the following
 *	  disclaimer.
 *
 *	- Redistributions in binary form must reproduce the above
 *	  copyright notice, this list of conditions and the following
 *	  disclaimer in the documentation and/or other materials
 *	  provided with the distribution.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include <linux/virtio_ring.h>

#include "virtio.h"

static bool virtio_rdma_vring_debug(void)
{
    const char *env = getenv("VRDMA_PROVIDER_DEBUG");

    return env && !strcmp(env, "1");
}

static __u32 vring_reset_reuse_state(struct virtio_rdma_vring *vring, __u32 num,
                                     __u16 avail_idx, __u16 used_idx,
                                     const char *reason)
{
    fprintf(stderr,
            "virtio_rdma: vring reuse state invalid (%s), resetting avail_idx %u -> used_idx %u (pool=%u depth=%u)\n",
            reason, avail_idx, used_idx, num, vring->ring.num);
    __sync_synchronize();
    vring->ring.avail->idx = cpu_to_virtio16(used_idx);
    __sync_synchronize();
    vring->next_avail = used_idx;
    vring->last_used_idx = used_idx;
    return 0;
}

static void vring_discard_reuse_state(struct virtio_rdma_vring *vring,
                                      __u32 num, __u16 avail_idx,
                                      __u16 used_idx, const char *reason)
{
    __u32 outstanding = (__u16)(avail_idx - used_idx);

    if (outstanding && virtio_rdma_vring_debug()) {
        fprintf(stderr,
                "virtio_rdma: vring reuse discarded %u stale descriptors (%s), resetting avail_idx %u -> used_idx %u (pool=%u depth=%u)\n",
                outstanding, reason ? reason : "new queue lifetime",
                avail_idx, used_idx, num, vring->ring.num);
    }
    __sync_synchronize();
    vring->ring.avail->idx = cpu_to_virtio16(used_idx);
    __sync_synchronize();
    vring->next_avail = used_idx;
    vring->last_used_idx = used_idx;
}

static __u32 vring_mark_inflight(struct virtio_rdma_vring *vring, __u32 num,
                                 bool *inflight)
{
    __u16 avail_idx = virtio16_to_cpu(vring->ring.avail->idx);
    __u16 used_idx = virtio16_to_cpu(vring->ring.used->idx);
    __u32 outstanding = (__u16)(avail_idx - used_idx);
    bool bad_state = false;
    __u32 invalid_cnt = 0;
    __u32 unmanaged_cnt = 0;
    __u16 scan_idx;
    __u16 first_invalid_id = 0;
    __u16 first_invalid_slot = 0;
    __u16 first_unmanaged_id = 0;
    __u16 first_unmanaged_slot = 0;
    __u32 i;
    __u32 inflight_cnt = 0;

    if (!num)
        return 0;

    if (outstanding > num) {
        fprintf(stderr,
                "virtio_rdma: vring outstanding window %u exceeds managed pool %u (depth=%u avail_idx=%u used_idx=%u)\n",
                outstanding, num, vring->ring.num, avail_idx, used_idx);
        return vring_reset_reuse_state(vring, num, avail_idx, used_idx,
                                       "outstanding window too large");
    }

    scan_idx = avail_idx - outstanding;
    for (i = 0; i < outstanding; i++, scan_idx++) {
        __u16 slot = scan_idx & (vring->ring.num - 1);
        __u16 desc_id = virtio16_to_cpu(vring->ring.avail->ring[slot]);

        if (desc_id >= vring->ring.num) {
            if (!invalid_cnt) {
                first_invalid_id = desc_id;
                first_invalid_slot = slot;
            }
            invalid_cnt++;
            bad_state = true;
            continue;
        }

        if (desc_id >= num) {
            if (!unmanaged_cnt) {
                first_unmanaged_id = desc_id;
                first_unmanaged_slot = slot;
            }
            unmanaged_cnt++;
            bad_state = true;
            continue;
        }

        if (!inflight[desc_id]) {
            inflight[desc_id] = true;
            inflight_cnt++;
        }
    }

    if (invalid_cnt) {
        fprintf(stderr,
                "virtio_rdma: vring reuse saw %u invalid desc ids, first=%u at slot=%u (depth=%u)\n",
                invalid_cnt, first_invalid_id, first_invalid_slot,
                vring->ring.num);
    }

    if (unmanaged_cnt) {
        fprintf(stderr,
                "virtio_rdma: vring reuse skipped %u unmanaged desc ids, first=%u at slot=%u (pool=%u depth=%u)\n",
                unmanaged_cnt, first_unmanaged_id, first_unmanaged_slot,
                num, vring->ring.num);
    }

    if (bad_state) {
        memset(inflight, 0, num * sizeof(*inflight));
        return vring_reset_reuse_state(vring, num, avail_idx, used_idx,
                                       "descriptor ids outside managed pool");
    }

    return inflight_cnt;
}

static inline void writew(uint16_t val, volatile void *addr)
{
    /*
     * Make descriptor/avail updates visible before ringing the MMIO
     * doorbell without paying for several full barriers per post.
     */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *(volatile uint16_t *)addr = val;
}

void vring_notify(struct virtio_rdma_vring *vring) {
    bool needs_kick;
    needs_kick = !(vring->ring.used->flags &
					cpu_to_virtio16(VRING_USED_F_NO_NOTIFY));
    if (needs_kick)
        writew(virtio16_to_cpu(vring->index), vring->doorbell);
}

int vring_init_pool(struct virtio_rdma_vring *vring, __u32 num, __u32 len,
                    bool writable, bool preserve_avail) {
    struct vring_desc *desc = vring->ring.desc;
    bool *inflight = NULL;
    __u32 i;
    void* buf = vring->kbuf;
    __u64 phys = vring->kbuf_addr;
    __u64 need;
    __u32 inflight_cnt = 0;
    __u16 avail_idx;
    __u16 used_idx;

    if (!buf || !phys)
        return -EINVAL;

    need = (__u64)num * len;
    if (vring->kbuf_len < need) {
        fprintf(stderr,
                "virtio_rdma: vring pool too small: num=%u len=%u need=%llu kbuf_len=%llu\n",
                num, len,
                (unsigned long long)need,
                (unsigned long long)vring->kbuf_len);
        return -EINVAL;
    }

    assert(vring->kbuf_len >= num * len);

    /*
     * Vrings are reused across repeated CQ/QP lifetimes inside one VM boot.
     * Never reset cursors back to 0.  CQ rings may preserve already-published
     * empty CQE buffers, while SQ/RQ rings start a new WQE lifetime from the
     * current used index so stale WQEs from interrupted tests are not replayed.
     */
    vring->free_head.next = NULL;
    avail_idx = virtio16_to_cpu(vring->ring.avail->idx);
    used_idx = virtio16_to_cpu(vring->ring.used->idx);
    vring->next_avail = avail_idx;
    vring->last_used_idx = used_idx;
    vring->pool_size = num;
    vring->pool_table = calloc(num, sizeof(struct virtio_rdma_buf_pool_entry));
    if (!vring->pool_table)
        return -ENOMEM;

    if (preserve_avail) {
        inflight = calloc(num, sizeof(*inflight));
        if (!inflight) {
            free(vring->pool_table);
            vring->pool_table = NULL;
            vring->pool_size = 0;
            return -ENOMEM;
        }

        inflight_cnt = vring_mark_inflight(vring, num, inflight);
    } else {
        vring_discard_reuse_state(vring, num, avail_idx, used_idx,
                                  "new SQ/RQ lifetime");
    }

    for (i = 0; i < num; i++, buf += len, phys += len) {
        desc[i].addr = cpu_to_virtio64(phys);
        desc[i].flags = writable ? cpu_to_virtio16(VRING_DESC_F_WRITE) : 0;

        vring->pool_table[i].desc = &desc[i];
        vring->pool_table[i].buf = buf;
        vring->pool_table[i].index = i;
        vring->pool_table[i].len = len;

        if (!inflight || !inflight[i])
            vring_flist_push(vring, &vring->pool_table[i]);
    }

    if (inflight_cnt && virtio_rdma_vring_debug()) {
        fprintf(stderr,
                "virtio_rdma: vring reuse preserved %u in-flight descriptors (pool=%u depth=%u avail_idx=%u used_idx=%u)\n",
                inflight_cnt, num, vring->ring.num, vring->next_avail,
                vring->last_used_idx);
    }

    free(inflight);
    return 0;
}

// This will not fail because buf_pool is smaller than vring
void vring_publish_avail(struct virtio_rdma_vring *vring)
{
    __atomic_store_n(&vring->ring.avail->idx,
                     cpu_to_virtio16(vring->next_avail),
                     __ATOMIC_RELEASE);
}

void vring_add_one_defer(struct virtio_rdma_vring *vring,
                         struct virtio_rdma_buf_pool_entry* entry,
                         __u32 len)
{
    __u16 avail_idx;

    assert(len <= entry->len);
    entry->desc->len = cpu_to_virtio32(len);

    avail_idx = vring->next_avail & (vring->ring.num - 1);
    vring->ring.avail->ring[avail_idx] = cpu_to_virtio16(entry->index);
    vring->next_avail++;
}

void vring_add_one(struct virtio_rdma_vring *vring,
                   struct virtio_rdma_buf_pool_entry* entry, __u32 len) {
    vring_add_one_defer(vring, entry, len);
    vring_publish_avail(vring);
}

struct virtio_rdma_buf_pool_entry* vring_get_one(
        struct virtio_rdma_vring *vring) {
    __u16 last_used;
    __u16 used_idx;
    __u32 idx;

    used_idx = virtio16_to_cpu(__atomic_load_n(&vring->ring.used->idx,
                                               __ATOMIC_ACQUIRE));
    if (vring->last_used_idx == used_idx)
        return NULL;

    while (vring->last_used_idx != used_idx) {
        last_used = vring->last_used_idx & (vring->ring.num - 1);
        idx = virtio32_to_cpu(vring->ring.used->ring[last_used].id);
        vring->last_used_idx++;

        if (idx >= vring->ring.num) {
            fprintf(stderr,
                    "virtio_rdma: bad used id %u (depth=%u slot=%u)\n",
                    idx, vring->ring.num, last_used);
            continue;
        }

        if (idx >= vring->pool_size) {
            fprintf(stderr,
                    "virtio_rdma: skipping unmanaged used id %u (pool=%u depth=%u slot=%u)\n",
                    idx, vring->pool_size, vring->ring.num, last_used);
            continue;
        }

        return &vring->pool_table[idx];
    }

    return NULL;
}

