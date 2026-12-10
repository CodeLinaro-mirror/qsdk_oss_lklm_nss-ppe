/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#ifndef __PPE_DRV_STC_H
#define __PPE_DRV_STC_H

#include <linux/hrtimer.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <fal_sampling.h>
#include <ppe_drv.h>
#include <ppe_stc.h>
#include <ppe_drv_v4.h>
#include <ppe_drv_v6.h>

#define PPE_STC_DEV_ID 0
#define PPE_STC_MAX_COUNTERS 256

/*
 * ppe_stc_buf
 *	PPE STC buffer index
 */
enum ppe_stc_buf {
	PPE_STC_BUFF0 = 0,	/* Buffer Index0 */
	PPE_STC_BUFF1 = 1,	/* Buffer Index1 */
};

/**
 * struct ppe_stc_polling_node - Node structure for tracking flows in STC
 * @cn_v4: Pointer to IPv4 connection structure
 * @cn_v6: Pointer to IPv6 connection structure
 * @node: Kernel list_head for linking into active or available lists
 * @orig_fls_conn: Original connection handle
 * @reply_fls_conn: Reply connection handle
 * @flow_index: Flow index of the flow in forward direction
 * @return_index: Return index  of the flow in return direction
 * @ip_version: IP version (4 or 6)
 * @flow_counter_index: Flow counter index
 * @return_counter_index: Return counter index
 */
struct ppe_stc_polling_node {
	struct ppe_drv_v4_conn *cn_v4;
	struct ppe_drv_v6_conn *cn_v6;
	struct list_head node;
	void *orig_fls_conn;
	void *reply_fls_conn;

	uint32_t flow_index;
	uint32_t return_index;

	uint8_t ip_version;
	uint8_t flow_counter_index;
	uint8_t return_counter_index;
};

/**
 * struct ppe_stc_polling - Main STC polling structure
 * @timer: High-resolution timer for periodic sampling
 * @state: Current buffer state (BUFF0 or BUFF1)
 * @index: Current buffer index (0 or 1)
 * @flow_count: Current number of tracked flows
 * @sampling_time: Sampling interval in milliseconds
 * @lock: Spinlock for thread-safe operations
 * @timer_started: Flag indicating if timer is running
 * @window_enabled: Flag indicating if sampling window is enabled
 * @fls_cb_registered: Check if fls callback registered
 * @create_cb: Callback for connection creation
 * @delete_cb: Callback for connection deletion
 * @stats_update_cb: Callback for statistics updates
 * @active_list: List of flows currently being sampled
 * @available_list: List of nodes with free counter pairs
 * @active_list_gen: Bumped whenever a node is unlinked from active_list; lets the
 *	polling timer detect a concurrent evict/delete across its per-flow unlock
 *
 * This structure maintains the state machine for STC sampling:
 * - Nodes start on available_list with a pre-assigned counter pair
 * - Once a flow is assigned, the node moves to active_list for active sampling
 * - When done, the node returns to available_list for reuse
 */
struct ppe_stc_polling {
	struct hrtimer timer;
	uint8_t state;
	enum ppe_stc_buf index;
	uint32_t flow_count;
	uint32_t sampling_time;
	spinlock_t lock;
	bool timer_started;
	bool window_enabled;
	bool fls_cb_registered;
	ppe_fls_conn_create_t create_cb;
	ppe_fls_conn_delete_t delete_cb;
	ppe_fls_stats_cb_t stats_update_cb;
	struct list_head active_list;
	struct list_head available_list;
	uint32_t active_list_gen;
};

/**
 * ppe_stc_fls_cb_registered() - Check if fls cb is registered
 */
bool ppe_stc_fls_cb_registered(void);

/**
 * ppe_stc_add_v4() - Add IPv4 connection to STC tracking
 * @cn: Pointer to IPv4 connection structure
 */
bool ppe_stc_add_v4(struct ppe_drv_v4_conn *cn);

/**
 * ppe_stc_add_v6() - Add IPv6 connection to STC tracking
 * @cn: Pointer to IPv6 connection structure
 */
bool ppe_stc_add_v6(struct ppe_drv_v6_conn *cn);

/**
 * ppe_stc_del_v4() - Remove IPv4 connection from STC tracking
 * @cn: Pointer to IPv4 connection structure
 */
void ppe_stc_del_v4(struct ppe_drv_v4_conn *cn);

/**
 * ppe_stc_del_v6() - Remove IPv6 connection from STC tracking
 * @cn: Pointer to IPv6 connection structure
 */
void ppe_stc_del_v6(struct ppe_drv_v6_conn *cn);

/**
 * ppe_stc_sampling_id_update_v4() - Re-apply sampling counter id after unidir rule update
 * @cn: Pointer to IPv4 connection structure
 * @flow_index: HW flow table index of the direction that was updated
 */
void ppe_stc_sampling_id_update_v4(struct ppe_drv_v4_conn *cn, uint32_t flow_index);

/**
 * ppe_stc_sampling_id_update_v6() - Re-apply sampling counter id after unidir rule update
 * @cn: Pointer to IPv6 connection structure
 * @flow_index: HW flow table index of the direction that was updated
 */
void ppe_stc_sampling_id_update_v6(struct ppe_drv_v6_conn *cn, uint32_t flow_index);

/**
 * ppe_stc_fls_conn_present() - Check if an FLS connection is in the STC (SAWF) block
 * @fls_conn: FLS connection handle (orig or reply direction)
 *
 * Returns true if a polling node in active_list owns this FLS connection.
 */
bool ppe_stc_fls_conn_present(void *fls_conn);

#endif /* __PPE_DRV_STC_H */
