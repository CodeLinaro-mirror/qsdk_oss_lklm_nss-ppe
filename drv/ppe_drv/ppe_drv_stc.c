/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */
#include <linux/module.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/list.h>
#include <linux/printk.h>
#include <ppe_drv/ppe_drv.h>
#include <ppe_drv_v4.h>
#include <ppe_drv_v6.h>
#include <ppe_stc.h>
#include "ppe_drv_stc.h"
#include "ppe_drv_stats.h"

/*
 * Sampling time in milliseconds (600ms as per requirement)
 */
#define PPE_STC_SAMPLING_TIME_MS 600

/*
 * Hardware clock frequency and scaling constants
 */
#if defined(NSS_PPE_IPQ52XX)
#define PPE_STC_CLOCK_FREQ_HZ 312500000	/* Hermosa (IPQ52xx) */
#elif defined(NSS_PPE_IPQ96XX)
#define PPE_STC_CLOCK_FREQ_HZ 475000000	/* Juhu (IPQ96xx) */
#else
#error "PPE STC clock frequency not defined for this SoC"
#endif
#define PPE_STC_CLOCK_DIVISOR 4
#define PPE_STC_NS_PER_S  1000000000

/*
 * IAT shift programmed into SAWF_FLOW_STATIS_CTRL7.IAT_SHIFT_BIT.
 * The HW IAT min/max/sum fields are 14 bits wide and count in units of
 * (1 << shift) clock ticks, so a smaller shift gives finer resolution but
 * overflows sooner. 13 gives ~69us resolution, a ~1.1s range and lets a
 * full 600ms window's iat_sum fit. Raw values must be converted with
 * (raw << PPE_STC_IAT_SHIFT_BIT).
 */
#define PPE_STC_IAT_SHIFT_BIT 13
#define PPE_STC_IAT_SHIFT_MAX 31	/* IAT_SHIFT_BIT is a 5-bit field */

struct ppe_stc_polling psp;

/*
 * IAT shift currently programmed in HW (and used to convert raw IAT values).
 * Tunable at load time or at runtime via
 * /sys/module/<module>/parameters/stc_iat_shift. Set only after
 * ppe_stc_config() has initialised psp.lock, so the setter knows whether it
 * can take the lock and reprogram HW.
 */
static unsigned int ppe_stc_iat_shift = PPE_STC_IAT_SHIFT_BIT;
static bool ppe_stc_ctrl_ready;

/*
 * ppe_stc_iat_shift_set()
 *	Validates the new shift and, once STC is configured, reprograms
 *	CTRL7 under psp.lock so the timer callback never converts a window
 *	with a shift that differs from what HW used.
 *	The first window sampled after a runtime change mixes both shifts and
 *	should be ignored.
 */
static int ppe_stc_iat_shift_set(const char *val, const struct kernel_param *kp)
{
	fal_sampling_ctrl_t ctrl_cfg;
	unsigned int shift;
	int ret;

	ret = kstrtouint(val, 0, &shift);
	if (ret) {
		return ret;
	}

	if (shift > PPE_STC_IAT_SHIFT_MAX) {
		ppe_drv_warn("stc_iat_shift %u out of range (0-%d)\n", shift, PPE_STC_IAT_SHIFT_MAX);
		return -EINVAL;
	}

	/*
	 * Before ppe_stc_config() just record the value; it is programmed
	 * there.
	 */
	if (!READ_ONCE(ppe_stc_ctrl_ready)) {
		ppe_stc_iat_shift = shift;
		return 0;
	}

	spin_lock_bh(&psp.lock);
	memset(&ctrl_cfg, 0, sizeof(ctrl_cfg));
	if (fal_sampling_ctrl_get(PPE_STC_DEV_ID, &ctrl_cfg) != SW_OK) {
		spin_unlock_bh(&psp.lock);
		ppe_drv_warn("Failed to read STC control for IAT shift update\n");
		return -EIO;
	}

	ctrl_cfg.iat_shift_bit = shift;
	if (fal_sampling_ctrl_set(PPE_STC_DEV_ID, &ctrl_cfg) != SW_OK) {
		spin_unlock_bh(&psp.lock);
		ppe_drv_warn("Failed to write STC control for IAT shift %u\n", shift);
		return -EIO;
	}

	ppe_stc_iat_shift = shift;
	spin_unlock_bh(&psp.lock);
	return 0;
}

static const struct kernel_param_ops ppe_stc_iat_shift_ops = {
	.set = ppe_stc_iat_shift_set,
	.get = param_get_uint,
};
module_param_cb(stc_iat_shift, &ppe_stc_iat_shift_ops, &ppe_stc_iat_shift, 0644);
MODULE_PARM_DESC(stc_iat_shift, "STC HW IAT shift bits (0-31); IAT unit = (1 << shift) clock ticks, default 13");

/*
 * ppe_stc_timer_start()
 *	Starts the high-resolution timer for periodic sampling
 *
 * @psp: Pointer to the STC polling structure
 */
static bool ppe_stc_timer_start(struct ppe_stc_polling *psp)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	ktime_t kt;

	/*
	 * Clear any stale miss counter before starting
	 */
	(void)fal_sampling_done_miss_counter_clear(PPE_STC_DEV_ID);

	/*
	 * Enable the sampling window on first flow
	 */
	if (!psp->window_enabled) {
		if (fal_sampling_window_en_set(PPE_STC_DEV_ID, 0, 1) != SW_OK) {
			ppe_drv_trace("Failed to enable sampling window on first flow\n");
			ppe_drv_stats_inc(&stc_stats->window_en_fail);
			return false;
		}

		psp->window_enabled = true;
	}

	/*
	 * Start timer matching sampling cadence
	 */
	if (!psp->timer_started) {
		kt = ms_to_ktime(PPE_STC_SAMPLING_TIME_MS);
		hrtimer_start(&(psp->timer), kt, HRTIMER_MODE_REL_SOFT);
		psp->timer_started = true;
	}

	return true;
}

/*
 * ppe_stc_hw_clear()
 *	Clears hardware registers and stops timer when no flows remain
 *
 * @psp: Pointer to the STC polling structure
 */
static void ppe_stc_hw_clear(struct ppe_stc_polling *psp)
{
	/*
	 * If no flows remain, stop timer and disable window to avoid misses
	 */
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;

	(void)fal_sampling_done_miss_counter_clear(PPE_STC_DEV_ID);

	if (psp->window_enabled) {
		if (fal_sampling_window_en_set(PPE_STC_DEV_ID, 0, 0) != SW_OK) {
			ppe_drv_warn("Failed to disable sampling window on last flow removal\n");
			ppe_drv_stats_inc(&stc_stats->window_dis_fail);
		}

		psp->window_enabled = false;
	}
}

/*
 * ppe_stc_find_node_by_orig_fls_conn()
 *	Finds a polling node by its orig_conn pointer
 *
 * @orig_fls_conn: Original connection handle to search for
 *
 * Returns: Pointer to ppe_stc_polling_node if found, NULL otherwise
 *
 * Note: Caller must hold psp.lock or ensure thread safety
*/
static struct ppe_stc_polling_node *ppe_stc_find_node_by_orig_fls_conn(void *orig_fls_conn)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	struct ppe_stc_polling_node *node;

	if (!orig_fls_conn) {
		ppe_drv_stats_inc(&stc_stats->fls_conn_null);
		return NULL;
	}

	/*
	 * Search in active_list (actively sampled flows)
	 */
	list_for_each_entry(node, &psp.active_list, node) {
		if (node->orig_fls_conn == orig_fls_conn) {
			return node;
		}
	}

	return NULL;
}


/*
 * ppe_stc_del_list_conn_common()
 *	Removes a connection from the active list
 *
 * @head: List head to search (active_list)
 * @cn_v4: IPv4 connection pointer (NULL if IPv6)
 * @cn_v6: IPv6 connection pointer (NULL if IPv4)
 * @is_v4: True if IPv4, false if IPv6
 * @decremented: Pointer to flag tracking if flow_count was decremented
 */
static void ppe_stc_del_list_conn_common(struct list_head *head,
					 void *cn_v4, void *cn_v6,
					 bool is_v4, bool *decremented)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	struct ppe_stc_polling_node *node, *tmp;
	uint8_t fw_ci_tmp, rv_ci_tmp;
	ppe_fls_conn_delete_t delete_cb;

	list_for_each_entry_safe(node, tmp, head, node) {
		bool match = is_v4 ? (node->cn_v4 == cn_v4) : (node->cn_v6 == cn_v6);
		if (match) {
			/*
			 * Snapshot the connection handles and clear them under
			 * psp.lock, then invoke delete_cb after releasing the
			 * lock.  delete_cb (fls_conn_delete) acquires fct.lock
			 * internally; calling it while holding psp.lock creates
			 * a lock-ordering inversion with any path that holds
			 * fct.lock and then tries to acquire psp.lock.
			 */
			void *orig = node->orig_fls_conn;
			void *reply = node->reply_fls_conn;
			node->orig_fls_conn = NULL;
			node->reply_fls_conn = NULL;

			if (psp.flow_count && !(*decremented)) {
				psp.flow_count--;
				*decremented = true;
				ppe_drv_stats_inc(&stc_stats->flow_del_success);
			}

			/*
			 * Remove from current list, clear flow-specific fields,
			 * preserve counter indices, and return to available pool.
			 */
			fw_ci_tmp = node->flow_counter_index;
			rv_ci_tmp = node->return_counter_index;
			list_del(&node->node);
			psp.active_list_gen++;

			/*
			 * Unbind the HW sampling counter so the hardware stops
			 * counting packets for this flow into the counter slot.
			 */
			if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, node->flow_index, 0) != SW_OK) {
				ppe_drv_warn("del: failed to unbind fw counter for flow %u\n", node->flow_index);
			}
			if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, node->return_index, 0) != SW_OK) {
				ppe_drv_warn("del: failed to unbind rv counter for flow %u\n", node->return_index);
			}

			memset(node, 0, sizeof(struct ppe_stc_polling_node));
			node->flow_counter_index = fw_ci_tmp;
			node->return_counter_index = rv_ci_tmp;
			/*
			 * Invoke delete_cb before recycling the node back to
			 * available_list.  Recycling first would allow a
			 * concurrent ppe_stc_add_v4/v6 to pop and reuse the
			 * node before delete_cb returns, creating a
			 * use-after-free on the recycled node.  delete_cb is
			 * still called without psp.lock to avoid the
			 * lock-ordering inversion with fct.lock documented
			 * above.  The caller holds psp.lock, so drop it around
			 * the callbacks and re-acquire before touching the list.
			 * The node is unlinked and zeroed, so it is unreachable
			 * by other paths until it is added to available_list.
			 */
			delete_cb = psp.delete_cb;
			if (delete_cb && (orig || reply)) {
				spin_unlock_bh(&psp.lock);
				if (orig)
					delete_cb(orig);
				if (reply)
					delete_cb(reply);
				spin_lock_bh(&psp.lock);
			}
			list_add(&node->node, &psp.available_list);
			ppe_drv_stats_inc(&stc_stats->active_to_available);
			return;
		}
	}
}

/*
 * ppe_stc_del_conn_common()
 *	Common helper to remove a connection from STC tracking lists.
 *	Handles active_list cleanup.
 *
 * @cn_v4: IPv4 connection pointer (NULL if IPv6)
 * @cn_v6: IPv6 connection pointer (NULL if IPv4)
 * @is_v4: True if IPv4, false if IPv6
 */
static void ppe_stc_del_conn_common(void *cn_v4, void *cn_v6, bool is_v4)
{
	bool decremented = false;

	if (!cn_v4 && !cn_v6)
		return;

	spin_lock_bh(&psp.lock);

	/*
	 * Active list cleanup
	 */
	ppe_stc_del_list_conn_common(&psp.active_list, cn_v4, cn_v6, is_v4, &decremented);

	/*
	 * If flow count is 0, then clear window enable register
	 */
	if (psp.flow_count == 0) {
		ppe_stc_hw_clear(&psp);

		/*
		 * Snapshot timer_started under the lock before releasing it.
		 * Releasing the lock before reading timer_started creates a
		 * race: another thread could call ppe_stc_add_v4 between the
		 * unlock and the hrtimer_cancel, starting a new timer that we
		 * would then incorrectly cancel.
		 */
		if (psp.timer_started) {
			psp.timer_started = false;
			spin_unlock_bh(&psp.lock);
			hrtimer_cancel(&psp.timer);
			return;
		}
	}

	spin_unlock_bh(&psp.lock);
}


/*
 * ppe_stc_sampling_counter_enable()
 *	Pops a node from the available pool, fills in flow-specific fields,
 *	and moves it to the active list.
 *
 * @flow_index: Hardware flow index in the forward direction
 * @return_index: Hardware flow index in the return direction
 * @ip_version: IP version (4 or 6)
 * @cn_v4: IPv4 connection pointer (NULL for IPv6)
 * @cn_v6: IPv6 connection pointer (NULL for IPv4)
 *
 * Returns: Pointer to the populated polling node, or NULL if no node is available
 */
static struct ppe_stc_polling_node *ppe_stc_sampling_counter_enable(
		uint32_t flow_index, uint32_t return_index,
		uint8_t ip_version, void *cn_v4, void *cn_v6)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	struct ppe_stc_polling_node *pspn;

	/*
	 * If no pre-allocated node is available, reject the flow.
	 */
	if (list_empty(&psp.available_list)) {
		ppe_drv_trace("No free available node to enable SAWF statistics\n");
		ppe_drv_stats_inc(&stc_stats->no_avail_list);
		return NULL;
	}

	/*
	 * Pop the first pre-allocated node from available_list and reuse it
	 * directly — counter indices are already set from ppe_stc_config().
	 */
	pspn = list_first_entry(&psp.available_list, struct ppe_stc_polling_node, node);
	list_del(&pspn->node);

	/*
	 * Fill in flow-specific fields; counter indices are preserved from config
	 */
	pspn->flow_index = flow_index;
	pspn->return_index = return_index;
	pspn->ip_version = ip_version;
	pspn->cn_v4 = cn_v4;
	pspn->cn_v6 = cn_v6;
	pspn->orig_fls_conn = NULL;
	pspn->reply_fls_conn = NULL;

	/*
	 * Bind flow->counter indices in HW immediately.
	 * On failure, move the node back to available_list before returning.
	 */
	if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, pspn->flow_index, pspn->flow_counter_index) != SW_OK) {
		ppe_drv_trace("Sampling index bind failed fw=%u ci=%u\n", pspn->flow_index, pspn->flow_counter_index);
		ppe_drv_stats_inc(&stc_stats->flow_sampling_id_fail);
		list_add(&pspn->node, &psp.available_list);
		return NULL;
	}

	if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, pspn->return_index, pspn->return_counter_index) != SW_OK) {
		ppe_drv_trace("Sampling index bind failed rv=%u ci=%u\n", pspn->return_index, pspn->return_counter_index);
		ppe_drv_stats_inc(&stc_stats->return_sampling_id_fail);
		/*
		 * Undo the forward binding that succeeded above so HW stops
		 * counting into this counter slot before the node is recycled.
		 */
		if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, pspn->flow_index, 0) != SW_OK) {
			ppe_drv_warn("Sampling index unbind failed fw=%u\n", pspn->flow_index);
		} else {
			ppe_drv_warn("Sampling index unbind passed fw=%u\n", pspn->flow_index);
		}

		list_add(&pspn->node, &psp.available_list);
		return NULL;
	}

	/*
	 * Add to active_list; incomplete first-window data is handled by FLS
	 */
	list_add(&pspn->node, &psp.active_list);

	ppe_drv_trace("Adding v4 flow: pspn->flow_index: %d pspn->return_index: %d pspn->flow_counter_index:%d pspn->return_counter_index:%d\n", pspn->flow_index, pspn->return_index, pspn->flow_counter_index, pspn->return_counter_index);
	return pspn;
}

/*
 * ppe_stc_buffer_miss_counter_status_check()
 *	Checks hardware buffer status and miss counter
 *
 * Returns: true if a valid sampling window is ready, false otherwise
 */
static bool ppe_stc_buffer_miss_counter_status_check(a_bool_t *buff0, a_bool_t *buff1)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	a_bool_t expected_ready = A_FALSE;
	uint32_t miss = 0;
	sw_error_t err;
	bool window_ready = false;
	enum ppe_stc_buf consumed_index = psp.index;

	/*
	 * HW ping-pong model: the hardware fills one buffer for exactly one
	 * sampling period (600 ms), sets its done-bit, then switches to the
	 * other buffer.  SW must follow the same alternation: always check the
	 * buffer that HW is expected to have just finished (psp.state), consume
	 * it, clear its done-bit, then advance psp.state to the other buffer so
	 * the next tick checks the correct one.
	 *
	 * Checking both buffers every tick and picking whichever is ready first
	 * breaks the alternation: if SW is ever late and both done-bits are set,
	 * the code would always pick BUFF0, never clear BUFF1, and BUFF1 would
	 * remain permanently marked done — causing every subsequent tick to see
	 * a spurious ready and the miss counter to fire continuously.
	 */
	err = fal_sampling_buff_status_get(PPE_STC_DEV_ID, psp.state, &expected_ready);
	if (err != SW_OK) {
		ppe_drv_warn("Failed to get BUFF%d status: %d\n", psp.state, err);
		ppe_drv_stats_inc(&stc_stats->buff_status_fail);
		*buff0 = A_FALSE;
		*buff1 = A_FALSE;
		return false;
	}

	if (expected_ready != A_TRUE) {
		/*
		 * Expected buffer not ready yet — HW is still filling it.
		 * Nothing to consume this tick; return without touching state.
		 * Use an explicit early return with both flags cleared rather than
		 * goto done: the done: block uses psp.index to decide which flag
		 * to export, but psp.index still holds the previous tick's value
		 * here, so it would export expected_ready (A_FALSE) into the wrong
		 * buffer slot — harmless today but fragile and misleading.
		 */
		*buff0 = A_FALSE;
		*buff1 = A_FALSE;
		return false;
	}

	/*
	 * The expected buffer is ready.  Record which buffer we are consuming
	 * and advance psp.state to the other buffer so the next tick checks
	 * the correct one.
	 *
	 * Use a local consumed_index rather than reading psp.index at the done:
	 * label: psp.index is a persistent field and its value at done: depends
	 * on which code path was taken, making the export logic at done: fragile.
	 * consumed_index is set exactly once here and used consistently below.
	 */
	consumed_index = (psp.state == FAL_SAMPL_BUFF0) ? PPE_STC_BUFF0 : PPE_STC_BUFF1;
	psp.index = consumed_index;
	psp.state = (psp.state == FAL_SAMPL_BUFF0) ? FAL_SAMPL_BUFF1 : FAL_SAMPL_BUFF0;
	ppe_drv_stats_inc(&stc_stats->buffer_switch_count);
	window_ready = true;

	/*
	 * Check the miss counter only when a valid window is ready.
	 * A non-zero value means HW completed one or more windows that SW did
	 * not consume in time.  Record the miss for statistics but still
	 * process the current ready buffer — its data is valid.
	 */
	err = fal_sampling_done_miss_counter_get(PPE_STC_DEV_ID, &miss);
	if (err != SW_OK) {
		ppe_drv_warn("Failed to get miss counter: %d\n", err);
		ppe_drv_stats_inc(&stc_stats->miss_counter_get_fail);
		/*
		 * miss_counter_get failed but the buffer done-bit is still set in
		 * HW.  psp.state has already been advanced to the next buffer, so
		 * this buffer will never be checked again on the next tick.  Signal
		 * the caller to clear the done-bit via buff0/buff1 so HW can start
		 * a fresh window; skip stats processing for this tick by returning
		 * false.
		 */
		if (consumed_index == PPE_STC_BUFF0) {
			*buff0 = A_TRUE;
			*buff1 = A_FALSE;
		} else {
			*buff0 = A_FALSE;
			*buff1 = A_TRUE;
		}
		return false;
	} else if (miss) {
		ppe_drv_stats_add(&stc_stats->sampling_miss_count, miss);
		ppe_drv_trace("SW missed %u sampling window(s)\n", miss);
		err = fal_sampling_done_miss_counter_clear(PPE_STC_DEV_ID);
		if (err != SW_OK) {
			ppe_drv_warn("Failed to clear miss counter: %d\n", err);
			ppe_drv_stats_inc(&stc_stats->miss_counter_clear_fail);
		}
	}

	/*
	 * Export the ready flag for the buffer we decided to consume so that
	 * ppe_stc_buffer_status_clear() clears the correct done-bit after
	 * processing.  The other buffer's flag is always A_FALSE — we never
	 * touch it in the same tick.
	 *
	 * Use consumed_index (set above when the buffer was found ready) rather
	 * than psp.index: psp.index is a persistent field whose value at this
	 * point is always equal to consumed_index on the success path, but using
	 * the local variable makes the intent explicit and removes the implicit
	 * dependency on psp.index not being modified between the assignment and
	 * this point.
	 */
	if (consumed_index == PPE_STC_BUFF0) {
		*buff0 = expected_ready;
		*buff1 = A_FALSE;
	} else {
		*buff0 = A_FALSE;
		*buff1 = expected_ready;
	}
	return window_ready;
}

/*
 * ppe_stc_handle_stop()
 *	Handles stopping of flow sampling and returns counter to available pool
 *
 * @pspn: Pointer to the polling node to stop
 */
static void ppe_stc_handle_stop(struct ppe_stc_polling_node *pspn)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	uint8_t fw_ci_tmp, rv_ci_tmp;
	uint8_t ip_version = pspn->ip_version;
	struct ppe_drv_v4_conn *cn_v4 = pspn->cn_v4;
	struct ppe_drv_v6_conn *cn_v6 = pspn->cn_v6;

	/*
	 * Remove from active_list
	 */
	list_del(&pspn->node);
	psp.active_list_gen++;

	/*
	 * Decrement the active flow count.  ppe_stc_del_list_conn_common
	 * decrements flow_count when removing via the normal delete path, but
	 * ppe_stc_handle_stop is also called from the eviction path
	 * (ppe_stc_evict_sawf_counter) which bypasses that helper.  Without
	 * this decrement, flow_count becomes stale and the timer may never
	 * stop when the last flow is removed via ppe_stc_del_v4/v6.
	 */
	if (psp.flow_count)
		psp.flow_count--;

	/*
	 * Unbind the HW sampling counter from both flow directions so the
	 * hardware stops counting packets for this flow into the counter slot.
	 * Without this, the HW flow table still references the counter and
	 * will keep accumulating stats into it even after the node is returned
	 * to available_list — potentially contaminating a new flow that reuses
	 * the same counter slot.
	 *
	 * Counter index 0 is used here as a safe "no-op" target: it is always
	 * in available_list after eviction (counter pairs start at 0,1) and
	 * will be cleared before being assigned to a new flow.
	 */
	if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, pspn->flow_index, 0) != SW_OK) {
		ppe_drv_warn("Failed to unbind fw sampling counter for flow %u\n", pspn->flow_index);
	}
	if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, pspn->return_index, 0) != SW_OK) {
		ppe_drv_warn("Failed to unbind rv sampling counter for flow %u\n", pspn->return_index);
	}

	/*
	 * Clear node and preserve counter indices
	 */
	fw_ci_tmp = pspn->flow_counter_index;
	rv_ci_tmp = pspn->return_counter_index;

	memset(pspn, 0, sizeof(struct ppe_stc_polling_node));
	pspn->flow_counter_index = fw_ci_tmp;
	pspn->return_counter_index = rv_ci_tmp;

	/*
	 * Add back to available_list
	 */
	list_add(&pspn->node, &psp.available_list);
	ppe_drv_stats_inc(&stc_stats->active_to_available);

	/*
	 * The flow is no longer attached to the SAWF sampling block (HWM
	 * exceeded, max windows reached or eviction). Clear SAWF_VALID on the
	 * owning connection, otherwise it is still believed to be STC-tracked.
	 * pspn was memset above, so the snapshot taken on entry is used.
	 */
	if (ip_version == 4 && cn_v4) {
		ppe_drv_v4_conn_flags_clear(cn_v4, PPE_DRV_V4_CONN_FLAG_SAWF_VALID);
	} else if (ip_version == 6 && cn_v6) {
		ppe_drv_v6_conn_flags_clear(cn_v6, PPE_DRV_V6_CONN_FLAG_SAWF_VALID);
	}
}

/*
 * ppe_stc_buffer_status_clear()
 *	Clears hardware buffer status after processing.
 *
 * @buff0_ready: A_TRUE if BUFF0 was consumed this tick and must be cleared.
 * @buff1_ready: A_TRUE if BUFF1 was consumed this tick and must be cleared.
 *
 * Exactly one of buff0_ready / buff1_ready is A_TRUE per tick; the other is
 * always A_FALSE because ppe_stc_buffer_miss_counter_status_check only ever
 * consumes the single expected buffer per invocation.
 */
static inline void ppe_stc_buffer_status_clear(a_bool_t buff0_ready, a_bool_t buff1_ready)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	sw_error_t err;

	if (buff0_ready == A_TRUE) {
		err = fal_sampling_buff_status_clear(PPE_STC_DEV_ID, FAL_SAMPL_BUFF0);
		if (err != SW_OK) {
			ppe_drv_warn("Failed to clear BUFF0 status: %d\n", err);
			ppe_drv_stats_inc(&stc_stats->buff_clear_fail);
		}
	}

	if (buff1_ready == A_TRUE) {
		err = fal_sampling_buff_status_clear(PPE_STC_DEV_ID, FAL_SAMPL_BUFF1);
		if (err != SW_OK) {
			ppe_drv_warn("Failed to clear BUFF1 status: %d\n", err);
			ppe_drv_stats_inc(&stc_stats->buff_clear_fail);
		}
	}
}

/*
 * ppe_stc_fls_data_tuple_fill()
 *	Fills flow tuple information into FLS data structure
 *
 * @pspn: Pointer to the polling node
 * @fls_data: Pointer to the FLS data structure to fill
 *
 * Returns: @None
 */
static void ppe_stc_fls_data_tuple_fill(struct ppe_stc_polling_node *pspn,
					struct ppe_stc_fls_data *fls_data)
{
	/*
	 * Fill tuple based fields based on IP version
	 */
	fls_data->ip_version = pspn->ip_version;
	if (pspn->ip_version == 4) {
		if (!pspn->cn_v4) {
			ppe_drv_warn("Invalid v4 connection pointer in polling node\n");
			return;
		}

		fls_data->src_ip[0] = pspn->cn_v4->pcf.match_src_ip;
		fls_data->dst_ip[0] = pspn->cn_v4->pcf.match_dest_ip;
		fls_data->src_port = pspn->cn_v4->pcf.match_src_ident;
		fls_data->dst_port = pspn->cn_v4->pcf.match_dest_ident;
		fls_data->protocol = pspn->cn_v4->pcf.match_protocol;
	} else {
		if (!pspn->cn_v6) {
			ppe_drv_warn("Invalid v6 connection pointer in polling node\n");
			return;
		}

		memcpy(fls_data->src_ip, pspn->cn_v6->pcf.match_src_ip, sizeof(uint32_t) * 4);
		memcpy(fls_data->dst_ip, pspn->cn_v6->pcf.match_dest_ip, sizeof(uint32_t) * 4);
		fls_data->src_port = pspn->cn_v6->pcf.match_src_ident;
		fls_data->dst_port = pspn->cn_v6->pcf.match_dest_ident;
		fls_data->protocol = pspn->cn_v6->pcf.match_protocol;
	}
}

/*
 * ppe_stc_polling_timer_callback()
 *	Polling timer callback to read FAL buffers every 600ms
 *
 * This function:
 * 1. Checks if HW buffer is ready via FAL API
 * 2. Collects statistics for all active flows
 * 3. Manages flow lifecycle (active -> available)
 * 4. Toggles between double buffers
 *
 * @timer: Pointer to the hrtimer structure
 *
 * Returns: HRTIMER_RESTART to continue periodic sampling
 */
static enum hrtimer_restart ppe_stc_polling_timer_callback(struct hrtimer *timer)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	fal_sampling_counter_entry_t counter;
	struct ppe_stc_fls_data fls_data = {0};
	struct ppe_stc_polling_node *pspn, *tmp;
	sw_error_t err;
	bool window_ready = false;
	uint32_t list_gen;
	a_bool_t buff0_ready = A_FALSE;
	a_bool_t buff1_ready = A_FALSE;
	enum ppe_stc_buf current_index;

	ppe_drv_stats_inc(&stc_stats->timer_callback_count);

	spin_lock_bh(&psp.lock);

	/*
	 * Only process active flows when a sampling window is ready and valid.
	 */
	window_ready = ppe_stc_buffer_miss_counter_status_check(&buff0_ready, &buff1_ready);
	current_index = psp.index;

	if (window_ready) {
		/*
		 * Cache the stats callback pointer and precompute the IAT
		 * conversion constants once per timer tick, not per flow.
		 * Both are invariant across the entire active_list iteration.
		 *
		 * IAT conversion: (raw << IAT_SHIFT_BIT) * (CLOCK_DIVISOR * NS_PER_S) / FREQ_HZ
		 * Precomputing iat_mul avoids two multiplications per IAT
		 * field per flow per direction.
		 */
		ppe_fls_stats_cb_t stats_cb = psp.stats_update_cb;
		const uint64_t iat_mul = (uint64_t)PPE_STC_CLOCK_DIVISOR * PPE_STC_NS_PER_S;
		const uint32_t iat_div = PPE_STC_CLOCK_FREQ_HZ;
		const uint32_t iat_shift = ppe_stc_iat_shift;

		/*
		 * Process all flows in the active_list.
		 * These are flows that have been assigned counters and are being monitored.
		 * list_for_each_entry_safe is used because ppe_stc_handle_stop() may
		 * remove the current node from active_list during iteration.
		 */
		list_for_each_entry_safe(pspn, tmp, &psp.active_list, node) {
			/*
			 * Zero only the counter fields.  Tuple fields
			 * (src/dst IP, ports, protocol) are always fully written
			 * by ppe_stc_fls_data_tuple_fill() before being read.
			 */
			memset(&fls_data.flow_cntr,   0, sizeof(fls_data.flow_cntr));
			memset(&fls_data.return_cntr, 0, sizeof(fls_data.return_cntr));

			/*
			 * Get forward flow counter
			 */
			err = fal_sampling_counter_get(PPE_STC_DEV_ID, current_index, pspn->flow_counter_index, &counter);
			if (err != SW_OK) {
				ppe_drv_warn("Failed to get fw counter %d for flow %d: %d\n", pspn->flow_counter_index, pspn->flow_index, err);
				ppe_drv_stats_inc(&stc_stats->hw_read_fail);
				goto skip_flow;
			}

			if (pspn->ip_version == 4) {
				ppe_drv_trace("after STC fw: flow_idx:%x src:%pI4:%u dst:%pI4:%u proto:%u pkts:%u bytes:%llu mbytes:%u maxbytes:%u iat_min:%u iat_max:%u oc_bytes:%u is_bytes:%u btime:%u ftime:%u iat_sum:%u flags:%u\n",
					pspn->flow_index,
					&pspn->cn_v4->pcf.match_src_ip, pspn->cn_v4->pcf.match_src_ident,
					&pspn->cn_v4->pcf.match_dest_ip, pspn->cn_v4->pcf.match_dest_ident,
					pspn->cn_v4->pcf.match_protocol,
					counter.matched_pkts, counter.matched_bytes,
					counter.bytes_min, counter.bytes_max,
					counter.packet_iat_min, counter.packet_iat_max,
					counter.burst_oc_bytes, counter.burst_is_bytes,
					counter.burst_timestamp, counter.flow_timestamp,
					counter.packet_iat_sum, counter.burst_flags);
			} else {
				ppe_drv_trace("after STC fw: flow_idx:%x src:%pI6c:%u dst:%pI6c:%u proto:%u pkts:%u bytes:%llu mbytes:%u maxbytes:%u iat_min:%u iat_max:%u oc_bytes:%u is_bytes:%u btime:%u ftime:%u iat_sum:%u flags:%u\n",
					pspn->flow_index,
					pspn->cn_v6->pcf.match_src_ip, pspn->cn_v6->pcf.match_src_ident,
					pspn->cn_v6->pcf.match_dest_ip, pspn->cn_v6->pcf.match_dest_ident,
					pspn->cn_v6->pcf.match_protocol,
					counter.matched_pkts, counter.matched_bytes,
					counter.bytes_min, counter.bytes_max,
					counter.packet_iat_min, counter.packet_iat_max,
					counter.burst_oc_bytes, counter.burst_is_bytes,
					counter.burst_timestamp, counter.flow_timestamp,
					counter.packet_iat_sum, counter.burst_flags);
			}

			fls_data.flow_cntr.matched_pkts    = counter.matched_pkts;
			fls_data.flow_cntr.matched_bytes   = counter.matched_bytes;
			fls_data.flow_cntr.bytes_min       = counter.bytes_min;
			fls_data.flow_cntr.bytes_max       = counter.bytes_max;
			fls_data.flow_cntr.packet_iat_min  = div_u64(((uint64_t)counter.packet_iat_min << iat_shift) * iat_mul, iat_div);
			fls_data.flow_cntr.packet_iat_max  = div_u64(((uint64_t)counter.packet_iat_max << iat_shift) * iat_mul, iat_div);
			fls_data.flow_cntr.packet_iat_sum  = div_u64(((uint64_t)counter.packet_iat_sum << iat_shift) * iat_mul, iat_div);
			fls_data.flow_cntr.burst_oc_bytes  = counter.burst_oc_bytes;
			fls_data.flow_cntr.burst_is_bytes  = counter.burst_is_bytes;
			fls_data.flow_cntr.burst_timestamp = (uint32_t)div_u64((uint64_t)counter.burst_timestamp * iat_mul, iat_div);
			fls_data.flow_cntr.burst_flags     = counter.burst_flags;
			fls_data.flow_cntr.flow_timestamp  = (uint32_t)div_u64((uint64_t)counter.flow_timestamp * iat_mul, iat_div);

			if (pspn->ip_version == 4) {
				ppe_drv_trace("after STC fw: flow_idx:%x src:%pI4:%u dst:%pI4:%u proto:%u pkts:%u bytes:%llu mbytes:%u maxbytes:%u iat_min:%u iat_max:%u oc_bytes:%u is_bytes:%u btime:%u ftime:%u iat_sum:%u flags:%u\n",
					pspn->flow_index,
					&pspn->cn_v4->pcf.match_src_ip, pspn->cn_v4->pcf.match_src_ident,
					&pspn->cn_v4->pcf.match_dest_ip, pspn->cn_v4->pcf.match_dest_ident,
					pspn->cn_v4->pcf.match_protocol,
					fls_data.flow_cntr.matched_pkts, fls_data.flow_cntr.matched_bytes,
					fls_data.flow_cntr.bytes_min, fls_data.flow_cntr.bytes_max,
					fls_data.flow_cntr.packet_iat_min, fls_data.flow_cntr.packet_iat_max,
					fls_data.flow_cntr.burst_oc_bytes, fls_data.flow_cntr.burst_is_bytes,
					fls_data.flow_cntr.burst_timestamp, fls_data.flow_cntr.flow_timestamp,
					fls_data.flow_cntr.packet_iat_sum, fls_data.flow_cntr.burst_flags);
			} else {
				ppe_drv_trace("after STC fw: flow_idx:%x src:%pI6c:%u dst:%pI6c:%u proto:%u pkts:%u bytes:%llu mbytes:%u maxbytes:%u iat_min:%u iat_max:%u oc_bytes:%u is_bytes:%u btime:%u ftime:%u iat_sum:%u flags:%u\n",
					pspn->flow_index,
					pspn->cn_v6->pcf.match_src_ip, pspn->cn_v6->pcf.match_src_ident,
					pspn->cn_v6->pcf.match_dest_ip, pspn->cn_v6->pcf.match_dest_ident,
					pspn->cn_v6->pcf.match_protocol,
					fls_data.flow_cntr.matched_pkts, fls_data.flow_cntr.matched_bytes,
					fls_data.flow_cntr.bytes_min, fls_data.flow_cntr.bytes_max,
					fls_data.flow_cntr.packet_iat_min, fls_data.flow_cntr.packet_iat_max,
					fls_data.flow_cntr.burst_oc_bytes, fls_data.flow_cntr.burst_is_bytes,
					fls_data.flow_cntr.burst_timestamp, fls_data.flow_cntr.flow_timestamp,
					fls_data.flow_cntr.packet_iat_sum, fls_data.flow_cntr.burst_flags);
			}

			/*
			 * Get reverse Counter
			 */
			err = fal_sampling_counter_get(PPE_STC_DEV_ID, current_index, pspn->return_counter_index, &counter);
			if (err != SW_OK) {
				ppe_drv_warn("Failed to get rv counter %d for flow %d: %d\n", pspn->return_counter_index, pspn->return_index, err);
				ppe_drv_stats_inc(&stc_stats->hw_read_fail);
				goto skip_flow;
			}

			fls_data.return_cntr.matched_pkts    = counter.matched_pkts;
			fls_data.return_cntr.matched_bytes   = counter.matched_bytes;
			fls_data.return_cntr.bytes_min       = counter.bytes_min;
			fls_data.return_cntr.bytes_max       = counter.bytes_max;
			fls_data.return_cntr.packet_iat_min  = div_u64(((uint64_t)counter.packet_iat_min << iat_shift) * iat_mul, iat_div);
			fls_data.return_cntr.packet_iat_max  = div_u64(((uint64_t)counter.packet_iat_max << iat_shift) * iat_mul, iat_div);
			fls_data.return_cntr.packet_iat_sum  = div_u64(((uint64_t)counter.packet_iat_sum << iat_shift) * iat_mul, iat_div);
			fls_data.return_cntr.burst_oc_bytes  = counter.burst_oc_bytes;
			fls_data.return_cntr.burst_is_bytes  = counter.burst_is_bytes;
			fls_data.return_cntr.burst_timestamp = (uint32_t)div_u64((uint64_t)counter.burst_timestamp * iat_mul, iat_div);
			fls_data.return_cntr.burst_flags     = counter.burst_flags;
			fls_data.return_cntr.flow_timestamp  = (uint32_t)div_u64((uint64_t)counter.flow_timestamp * iat_mul, iat_div);

			if (pspn->ip_version == 4) {
				ppe_drv_trace("after STC rv: return_idx:%x src:%pI4:%u dst:%pI4:%u proto:%u pkts:%u bytes:%llu mbytes:%u maxbytes:%u iat_min:%u iat_max:%u oc_bytes:%u is_bytes:%u btime:%u ftime:%u iat_sum:%u flags:%u\n",
					pspn->return_index,
					&pspn->cn_v4->pcf.match_dest_ip, pspn->cn_v4->pcf.match_dest_ident,
					&pspn->cn_v4->pcf.match_src_ip, pspn->cn_v4->pcf.match_src_ident,
					pspn->cn_v4->pcf.match_protocol,
					fls_data.return_cntr.matched_pkts, fls_data.return_cntr.matched_bytes,
					fls_data.return_cntr.bytes_min, fls_data.return_cntr.bytes_max,
					fls_data.return_cntr.packet_iat_min, fls_data.return_cntr.packet_iat_max,
					fls_data.return_cntr.burst_oc_bytes, fls_data.return_cntr.burst_is_bytes,
					fls_data.return_cntr.burst_timestamp, fls_data.return_cntr.flow_timestamp,
					fls_data.return_cntr.packet_iat_sum, fls_data.return_cntr.burst_flags);
			} else {
				ppe_drv_trace("after STC rv: return_idx:%x src:%pI6c:%u dst:%pI6c:%u proto:%u pkts:%u bytes:%llu mbytes:%u maxbytes:%u iat_min:%u iat_max:%u oc_bytes:%u is_bytes:%u btime:%u ftime:%u iat_sum:%u flags:%u\n",
					pspn->return_index,
					pspn->cn_v6->pcf.match_dest_ip, pspn->cn_v6->pcf.match_dest_ident,
					pspn->cn_v6->pcf.match_src_ip, pspn->cn_v6->pcf.match_src_ident,
					pspn->cn_v6->pcf.match_protocol,
					fls_data.return_cntr.matched_pkts, fls_data.return_cntr.matched_bytes,
					fls_data.return_cntr.bytes_min, fls_data.return_cntr.bytes_max,
					fls_data.return_cntr.packet_iat_min, fls_data.return_cntr.packet_iat_max,
					fls_data.return_cntr.burst_oc_bytes, fls_data.return_cntr.burst_is_bytes,
					fls_data.return_cntr.burst_timestamp, fls_data.return_cntr.flow_timestamp,
					fls_data.return_cntr.packet_iat_sum, fls_data.return_cntr.burst_flags);
			}
			ppe_stc_fls_data_tuple_fill(pspn, &fls_data);

			if (stats_cb && pspn->orig_fls_conn) {
				void *orig_conn = pspn->orig_fls_conn;

				/*
				 * Release psp.lock before invoking the stats
				 * callback.  The callback (fls_conn_ppe_stc_packet_cb)
				 * acquires fct.lock internally; holding psp.lock across
				 * it creates a lock-ordering dependency and blocks
				 * concurrent ppe_stc_add/del operations for the full
				 * duration of FLS stats processing.
				 *
				 * orig_conn lifetime: the FLS connection object is freed
				 * only via ppe_stc_del_v4/v6 → ppe_stc_del_list_conn_common
				 * which holds psp.lock and NULLs orig_fls_conn before
				 * calling delete_cb.  Since we read orig_fls_conn under
				 * psp.lock above, and the node is still in active_list
				 * (we did not call ppe_stc_handle_stop), the connection
				 * object is guaranteed live for the duration of the call.
				 *
				 * tmp (the pre-fetched "next" node for this
				 * list_for_each_entry_safe iteration) is NOT similarly
				 * protected: a concurrent ppe_stc_evict_sawf_counter() or
				 * ppe_stc_del_v4/v6() can run while psp.lock is dropped
				 * below and unlink+recycle tmp via ppe_stc_handle_stop(),
				 * which would corrupt the iteration if we blindly resumed
				 * from it. active_list_gen is bumped by every such removal,
				 * so snapshot it here and check it after relocking; on a
				 * mismatch we cannot trust tmp (or pspn) any further and
				 * stop walking active_list for this tick — the untouched
				 * flows remain correctly linked and are picked up on the
				 * next ~600ms tick.
				 */
				list_gen = psp.active_list_gen;

				spin_unlock_bh(&psp.lock);
				stats_cb(orig_conn, &fls_data);
				ppe_drv_stats_inc(&stc_stats->stats_update_success);
				spin_lock_bh(&psp.lock);

				if (psp.active_list_gen != list_gen) {
					break;
				}
			}
skip_flow:;
		}
	}

	/*
	 * Clear buffer status after processing or on a miss.
	 * On a miss the buffer must be cleared so HW can start a fresh window;
	 * skipping the clear would leave the buffer marked ready and cause the
	 * miss warning to fire on every subsequent timer tick.
	 */
	spin_unlock_bh(&psp.lock);

	/*
	 * Both ppe_stc_buffer_status_clear() and hrtimer_forward() operate
	 * only on hardware registers and the timer struct respectively —
	 * neither touches the psp lists or callbacks.  Executing them outside
	 * psp.lock reduces the lock hold time by the FAL register write
	 * latency and the hrtimer arithmetic, freeing the lock sooner for
	 * concurrent ppe_stc_add/del callers.
	 */
	ppe_stc_buffer_status_clear(buff0_ready, buff1_ready);

	/*
	 * hrtimer_forward_now() advances the expiry by the minimum number of
	 * period multiples needed to place it past the current clock time,
	 * keeping SW phase-locked with the HW 600 ms sampling window.
	 */
	hrtimer_forward_now(timer, ms_to_ktime(psp.sampling_time));
	return HRTIMER_RESTART;
}

/*
 * ppe_stc_evict_sawf_counter()
 *	Evict SAWF counter for a flow once classified
 */
void ppe_stc_evict_sawf_counter(void *orig_fls_conn)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	struct ppe_stc_polling_node *pspn = NULL;

	spin_lock_bh(&psp.lock);
	pspn = ppe_stc_find_node_by_orig_fls_conn(orig_fls_conn);
	if (!pspn) {
		ppe_drv_warn("Flow not found in active list during eviction\n");
		spin_unlock_bh(&psp.lock);
		ppe_drv_stats_inc(&stc_stats->evict_node_not_found);
		return;
	}

	ppe_stc_handle_stop(pspn);
	ppe_drv_stats_inc(&stc_stats->num_flow_evicted);

	/*
	 * If no flows remain after eviction, stop the timer and disable the
	 * HW sampling window.  Mirror ppe_stc_del_conn_common: snapshot and
	 * clear timer_started under the lock so a concurrent ppe_stc_add_v4/v6
	 * cannot start a new timer between the unlock and hrtimer_cancel.
	 */
	if (psp.flow_count == 0) {
		ppe_stc_hw_clear(&psp);
		if (psp.timer_started) {
			psp.timer_started = false;
			spin_unlock_bh(&psp.lock);
			hrtimer_cancel(&psp.timer);
			return;
		}
	}

	spin_unlock_bh(&psp.lock);
}
EXPORT_SYMBOL(ppe_stc_evict_sawf_counter);

/*
 * ppe_stc_fls_conn_present()
 *	Returns true if the FLS connection is tracked in the STC active list
 *
 * Takes psp.lock only; psp.lock never nests p->lock, so callers may hold p->lock.
 */
bool ppe_stc_fls_conn_present(void *fls_conn)
{
	struct ppe_stc_polling_node *node;
	bool found = false;

	if (!fls_conn) {
		return false;
	}

	spin_lock_bh(&psp.lock);
	list_for_each_entry(node, &psp.active_list, node) {
		if (node->orig_fls_conn == fls_conn || node->reply_fls_conn == fls_conn) {
			found = true;
			break;
		}
	}
	spin_unlock_bh(&psp.lock);

	return found;
}

/*
 * ppe_stc_add_v4()
 *	Adds a v4 connection to the list of connections to be polled
 *
 * @cn: Pointer to the IPv4 connection structure
 */
bool ppe_stc_add_v4(struct ppe_drv_v4_conn *cn)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	struct ppe_stc_polling_node *pspn;
	void *orig_fls_conn = NULL;
	void *reply_fls_conn = NULL;

	if (!cn) {
		ppe_drv_trace("NULL connection passed to ppe_stc_add_v4\n");
		ppe_drv_stats_inc(&stc_stats->v4_add_null_conn);
		return false;
	}

	spin_lock_bh(&psp.lock);

	/*
	 * Pop a pre-allocated node from available_list and fill in flow fields.
	 * No dynamic allocation needed — nodes are pre-allocated in ppe_stc_config().
	 */
	pspn = ppe_stc_sampling_counter_enable(cn->pcf.pf->index, cn->pcr.pf->index,
						4, cn, NULL);
	if (!pspn) {
		ppe_drv_trace("PPE STC timer counter enable failed\n");
		ppe_drv_stats_inc(&stc_stats->flow_add_fail_no_counter);
		spin_unlock_bh(&psp.lock);
		return false;
	}

	/*
	 * Snapshot create_cb under the lock, then release before calling it.
	 * create_cb acquires fct.lock internally; calling it while holding
	 * psp.lock creates the same lock-ordering inversion as delete_cb.
	 */
	if (psp.create_cb) {
		ppe_fls_conn_create_t cached_create_cb = psp.create_cb;

		spin_unlock_bh(&psp.lock);
		orig_fls_conn = NULL;
		reply_fls_conn = NULL;
		cached_create_cb(4, cn->pcf.match_protocol,
			&cn->pcf.match_src_ip,
			cn->pcf.match_src_ident,
			&cn->pcf.xlate_dest_ip,
			cn->pcf.xlate_dest_ident,
			&orig_fls_conn,
			&reply_fls_conn);
		spin_lock_bh(&psp.lock);

		/*
		 * Re-validate pspn after re-acquiring the lock.  A concurrent
		 * ppe_stc_del_v4(cn) could have found pspn on active_list by
		 * cn_v4==cn, memset it, and returned it to available_list while
		 * we held no lock.  Writing orig_fls_conn to a recycled node
		 * would corrupt whatever flow now owns it.
		 */
		if (pspn->cn_v4 != cn) {
			/*
			 * Node was deleted under us.  Discard the FLS handles
			 * that create_cb just allocated and bail out.
			 */
			spin_unlock_bh(&psp.lock);
			if (psp.delete_cb) {
				if (orig_fls_conn)
					psp.delete_cb(orig_fls_conn);
				if (reply_fls_conn)
					psp.delete_cb(reply_fls_conn);
			}
			ppe_drv_stats_inc(&stc_stats->flow_add_fail_no_counter);
			return false;
		}

		if (orig_fls_conn && reply_fls_conn) {
			pspn->orig_fls_conn = orig_fls_conn;
			pspn->reply_fls_conn = reply_fls_conn;
			cn->pcf.fls_conn = orig_fls_conn;
			cn->pcr.fls_conn = reply_fls_conn;
		} else if (orig_fls_conn || reply_fls_conn) {
			/*
			 * create_cb only allocated one of the two handles.  Release
			 * it now instead of leaking it, since it is never wired up
			 * into pspn/cn without its counterpart.
			 */
			spin_unlock_bh(&psp.lock);
			if (psp.delete_cb) {
				if (orig_fls_conn)
					psp.delete_cb(orig_fls_conn);
				if (reply_fls_conn)
					psp.delete_cb(reply_fls_conn);
			}
			spin_lock_bh(&psp.lock);
		}
	}

	/*
	 * Start timer if this is the first flow
	 */
	if (psp.flow_count == 0) {
		if (!ppe_stc_timer_start(&psp)) {
			ppe_drv_trace("PPE STC timer start failed\n");
			ppe_drv_stats_inc(&stc_stats->v4_timer_start_fail);

			/*
			 * Snapshot and clear FLS handles under the lock, then
			 * call delete_cb outside the lock to avoid the
			 * lock-ordering inversion with fct.lock.
			 */
			orig_fls_conn = pspn->orig_fls_conn;
			reply_fls_conn = pspn->reply_fls_conn;
			pspn->orig_fls_conn = NULL;
			pspn->reply_fls_conn = NULL;

			/*
			 * Unbind the HW sampling counter before returning the
			 * node to available_list.  ppe_stc_sampling_counter_enable
			 * already called fal_flow_sampling_id_set() to bind the
			 * counter; without clearing it here the HW flow table
			 * still references the counter slot after it is recycled.
			 */
			if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, pspn->flow_index, 0) != SW_OK) {
				ppe_drv_warn("add fail: unbind fw counter failed for flow %u\n", pspn->flow_index);
			}
			if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, pspn->return_index, 0) != SW_OK) {
				ppe_drv_warn("add fail: unbind rv counter failed for flow %u\n", pspn->return_index);
			}

			/*
			 * Remove node from active list and return to available
			 */
			list_del(&pspn->node);
			list_add(&pspn->node, &psp.available_list);

			spin_unlock_bh(&psp.lock);

			if (psp.delete_cb) {
				if (orig_fls_conn)
					psp.delete_cb(orig_fls_conn);
				if (reply_fls_conn)
					psp.delete_cb(reply_fls_conn);
			}
			return false;
		}
	}

	/*
	 * Increment flow_count after starting timer check to ensure first flow starts sampling.
	 */
	psp.flow_count++;
	ppe_drv_stats_inc(&stc_stats->flow_add_success);
	spin_unlock_bh(&psp.lock);
	return true;
}

/*
 * ppe_stc_add_v6()
 *	Adds a v6 connection to the list of connections to be polled
 *
 * @cn: Pointer to the IPv6 connection structure
 */
bool ppe_stc_add_v6(struct ppe_drv_v6_conn *cn)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	struct ppe_stc_polling_node *pspn;
	void *orig_fls_conn = NULL;
	void *reply_fls_conn = NULL;

	if (!cn) {
		ppe_drv_warn("NULL connection passed to ppe_stc_add_v6\n");
		ppe_drv_stats_inc(&stc_stats->v6_add_null_conn);
		return false;
	}

	spin_lock_bh(&psp.lock);

	/*
	 * Pop a pre-allocated node from available_list and fill in flow fields.
	 * No dynamic allocation needed — nodes are pre-allocated in ppe_stc_config().
	 */
	pspn = ppe_stc_sampling_counter_enable(cn->pcf.pf->index, cn->pcr.pf->index,
						6, NULL, cn);
	if (!pspn) {
		ppe_drv_warn("PPE STC timer counter enable failed\n");
		ppe_drv_stats_inc(&stc_stats->flow_add_fail_no_counter);
		spin_unlock_bh(&psp.lock);
		return false;
	}

	/*
	 * Snapshot create_cb under the lock, then release before calling it.
	 * create_cb acquires fct.lock internally; calling it while holding
	 * psp.lock creates the same lock-ordering inversion as delete_cb.
	 */
	if (psp.create_cb) {
		ppe_fls_conn_create_t cached_create_cb = psp.create_cb;

		spin_unlock_bh(&psp.lock);
		orig_fls_conn = NULL;
		reply_fls_conn = NULL;
		cached_create_cb(6, cn->pcf.match_protocol,
			cn->pcf.match_src_ip,
			cn->pcf.match_src_ident,
			cn->pcf.xlate_dest_ip,
			cn->pcf.xlate_dest_ident,
			&orig_fls_conn,
			&reply_fls_conn);
		spin_lock_bh(&psp.lock);

		/*
		 * Re-validate pspn after re-acquiring the lock.  A concurrent
		 * ppe_stc_del_v6(cn) could have found pspn on active_list by
		 * cn_v6==cn, memset it, and returned it to available_list while
		 * we held no lock.  Writing orig_fls_conn to a recycled node
		 * would corrupt whatever flow now owns it.
		 */
		if (pspn->cn_v6 != cn) {
			/*
			 * Node was deleted under us.  Discard the FLS handles
			 * that create_cb just allocated and bail out.
			 */
			spin_unlock_bh(&psp.lock);
			if (psp.delete_cb) {
				if (orig_fls_conn)
					psp.delete_cb(orig_fls_conn);
				if (reply_fls_conn)
					psp.delete_cb(reply_fls_conn);
			}
			ppe_drv_stats_inc(&stc_stats->flow_add_fail_no_counter);
			return false;
		}

		if (orig_fls_conn && reply_fls_conn) {
			pspn->orig_fls_conn = orig_fls_conn;
			pspn->reply_fls_conn = reply_fls_conn;
			cn->pcf.fls_conn = orig_fls_conn;
			cn->pcr.fls_conn = reply_fls_conn;
		} else if (orig_fls_conn || reply_fls_conn) {
			/*
			 * create_cb only allocated one of the two handles.  Release
			 * it now instead of leaking it, since it is never wired up
			 * into pspn/cn without its counterpart.
			 */
			spin_unlock_bh(&psp.lock);
			if (psp.delete_cb) {
				if (orig_fls_conn)
					psp.delete_cb(orig_fls_conn);
				if (reply_fls_conn)
					psp.delete_cb(reply_fls_conn);
			}
			spin_lock_bh(&psp.lock);
		}
	}

	/*
	 * Start timer if this is the first flow
	 */
	if (psp.flow_count == 0) {
		if (!ppe_stc_timer_start(&psp)) {
			ppe_drv_warn("PPE STC timer start failed\n");
			ppe_drv_stats_inc(&stc_stats->v6_timer_start_fail);

			/*
			 * Snapshot and clear FLS handles under the lock, then
			 * call delete_cb outside the lock to avoid the
			 * lock-ordering inversion with fct.lock.
			 */
			orig_fls_conn = pspn->orig_fls_conn;
			reply_fls_conn = pspn->reply_fls_conn;
			pspn->orig_fls_conn = NULL;
			pspn->reply_fls_conn = NULL;

			/*
			 * Unbind the HW sampling counter before returning the
			 * node to available_list.  ppe_stc_sampling_counter_enable
			 * already called fal_flow_sampling_id_set() to bind the
			 * counter; without clearing it here the HW flow table
			 * still references the counter slot after it is recycled.
			 */
			if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, pspn->flow_index, 0) != SW_OK) {
				ppe_drv_warn("add fail: unbind fw counter failed for flow %u\n", pspn->flow_index);
			}
			if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, pspn->return_index, 0) != SW_OK) {
				ppe_drv_warn("add fail: unbind rv counter failed for flow %u\n", pspn->return_index);
			}

			/*
			 * Remove node from active list and return to available
			 */
			list_del(&pspn->node);
			list_add(&pspn->node, &psp.available_list);

			spin_unlock_bh(&psp.lock);

			if (psp.delete_cb) {
				if (orig_fls_conn)
					psp.delete_cb(orig_fls_conn);
				if (reply_fls_conn)
					psp.delete_cb(reply_fls_conn);
			}
			return false;
		}
	}

	psp.flow_count++;
	ppe_drv_stats_inc(&stc_stats->flow_add_success);
	spin_unlock_bh(&psp.lock);
	return true;
}

/*
 * ppe_stc_del_v4()
 *	Removes a v4 connection from STC tracking and frees any queued nodes.
 *
 * @cn: Pointer to the IPv4 connection structure
 */
void ppe_stc_del_v4(struct ppe_drv_v4_conn *cn)
{
	ppe_stc_del_conn_common(cn, NULL, true);
}

/*
 * ppe_stc_del_v6()
 *	Removes a v6 connection from STC tracking and frees any queued nodes.
 *
 * @cn: Pointer to the IPv6 connection structure
 */
void ppe_stc_del_v6(struct ppe_drv_v6_conn *cn)
{
	ppe_stc_del_conn_common(NULL, cn, false);
}

/*
 * ppe_stc_sampling_id_update_v4()
 *	Re-applies the sampling counter id for the updated flow direction after
 *	a unidir rule update. ppe_drv_flow_accel_enable() and ppe_drv_flow_valid_set()
 *	both do a read-modify-write on in_flow_tbl which clobbers counter_id.
 *	This function restores it after those writes complete.
 *
 * @cn: Pointer to the IPv4 connection structure
 * @flow_index: HW flow table index of the direction that was updated
 */
void ppe_stc_sampling_id_update_v4(struct ppe_drv_v4_conn *cn, uint32_t flow_index)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	struct ppe_stc_polling_node *node, *tmp;
	bool found = false;

	spin_lock_bh(&psp.lock);

	/*
	 * Search active_list for the flow owning this connection.
	 */
	list_for_each_entry_safe(node, tmp, &psp.active_list, node) {
		if (node->cn_v4 != cn)
			continue;
		found = true;
		break;
	}

	if (found) {
		if (node->flow_index == flow_index) {
			if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, node->flow_index,
						     node->flow_counter_index) != SW_OK) {
				ppe_drv_warn("sampling id restore failed fw_idx=%u ci=%u\n",
					     node->flow_index, node->flow_counter_index);
				ppe_drv_stats_inc(&stc_stats->flow_sampling_id_fail);
			}
		} else if (node->return_index == flow_index) {
			if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, node->return_index,
						     node->return_counter_index) != SW_OK) {
				ppe_drv_warn("sampling id restore failed rv_idx=%u ci=%u\n",
					     node->return_index, node->return_counter_index);
				ppe_drv_stats_inc(&stc_stats->return_sampling_id_fail);
			}
		}
	}

	spin_unlock_bh(&psp.lock);
}

/*
 * ppe_stc_sampling_id_update_v6()
 *	Re-applies the sampling counter id for the updated flow direction after
 *	a unidir rule update for IPv6 connections.
 *
 * @cn: Pointer to the IPv6 connection structure
 * @flow_index: HW flow table index of the direction that was updated
 */
void ppe_stc_sampling_id_update_v6(struct ppe_drv_v6_conn *cn, uint32_t flow_index)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	struct ppe_stc_polling_node *node, *tmp;
	bool found = false;

	spin_lock_bh(&psp.lock);

	/*
	 * Search active_list for the flow owning this connection.
	 */
	list_for_each_entry_safe(node, tmp, &psp.active_list, node) {
		if (node->cn_v6 != cn)
			continue;
		found = true;
		break;
	}

	if (found) {
		if (node->flow_index == flow_index) {
			if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, node->flow_index,
						     node->flow_counter_index) != SW_OK) {
				ppe_drv_warn("sampling id restore failed fw_idx=%u ci=%u\n",
					     node->flow_index, node->flow_counter_index);
				ppe_drv_stats_inc(&stc_stats->flow_sampling_id_fail);
			}
		} else if (node->return_index == flow_index) {
			if (fal_flow_sampling_id_set(PPE_STC_DEV_ID, node->return_index,
						     node->return_counter_index) != SW_OK) {
				ppe_drv_warn("sampling id restore failed rv_idx=%u ci=%u\n",
					     node->return_index, node->return_counter_index);
				ppe_drv_stats_inc(&stc_stats->return_sampling_id_fail);
			}
		}
	}

	spin_unlock_bh(&psp.lock);
}

/*
 * ppe_stc_unregister()
 *	Unregister flow statistics functions with PPE.
 *
 * @create_cb: Callback function for connection creation
 * @delete_cb: Callback function for connection deletion
 * @stats_update_cb: Callback function for statistics updates
 */
void ppe_stc_unregister()
{

	spin_lock_bh(&psp.lock);
	psp.create_cb = NULL;
	psp.delete_cb = NULL;
	psp.stats_update_cb = NULL;
	psp.fls_cb_registered = false;
	spin_unlock_bh(&psp.lock);
}
EXPORT_SYMBOL(ppe_stc_unregister);

/*
 * ppe_stc_register()
 *	Register flow statistics functions with PPE.
 *
 * @create_cb: Callback function for connection creation
 * @delete_cb: Callback function for connection deletion
 * @stats_update_cb: Callback function for statistics updates
 */
void ppe_stc_register(ppe_fls_conn_create_t create_cb, ppe_fls_conn_delete_t delete_cb, ppe_fls_stats_cb_t stats_update_cb)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;

	spin_lock_bh(&psp.lock);

	if (psp.create_cb || psp.delete_cb || psp.stats_update_cb) {
		ppe_drv_warn("STC callbacks already registered\n");
		ppe_drv_stats_inc(&stc_stats->cb_already_registered);
		spin_unlock_bh(&psp.lock);
		return;
	}

	psp.create_cb = create_cb;
	psp.delete_cb = delete_cb;
	psp.stats_update_cb = stats_update_cb;

	psp.fls_cb_registered = true;
	spin_unlock_bh(&psp.lock);
}
EXPORT_SYMBOL(ppe_stc_register);

/*
 * ppe_stc_burst_threshold_set()
 *	Configure STC burst threshold parameters
 *
 * @burst_threshold: Burst threshold value in milliseconds
 *
 * Returns: 0 on success, error code on failure
 */
int ppe_stc_burst_threshold_set(uint32_t burst_threshold)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	fal_sampling_burst_cfg_t fal_sampling_cfg;
	int ret;

	ret = fal_sampling_burst_cfg_get(PPE_STC_DEV_ID, &fal_sampling_cfg);
	if (ret) {
		ppe_drv_trace("STC burst configuration failed: %d\n", ret);
		ppe_drv_stats_inc(&stc_stats->burst_long_intvl_set_fail);
		return ret;
	}

	/*
	 * Configure burst parameters
	 */
	fal_sampling_cfg.burst_threshold = burst_threshold;

	ppe_drv_trace("STC burst config: threshold=%d\n", burst_threshold);

	ret = fal_sampling_burst_cfg_set(PPE_STC_DEV_ID, &fal_sampling_cfg);
	if (ret) {
		ppe_drv_trace("STC burst configuration failed: %d\n", ret);
		ppe_drv_stats_inc(&stc_stats->burst_threshold_set_fail);
		return ret;
	}

	return 0;
}
EXPORT_SYMBOL(ppe_stc_burst_threshold_set);

/*
 * ppe_stc_burst_short_interval_set()
 *	Configure STC burst short parameters
 *
 * @burst_short_intvl: Burst short interval in milliseconds
 *
 * Returns: 0 on success, error code on failure
 */
int ppe_stc_burst_short_interval_set(uint32_t burst_short_intvl)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	fal_sampling_burst_cfg_t fal_sampling_cfg;
	int ret;
	uint64_t freq_mul;

	ret = fal_sampling_burst_cfg_get(PPE_STC_DEV_ID, &fal_sampling_cfg);
	if (ret) {
		ppe_drv_trace("STC burst configuration failed: %d\n", ret);
		ppe_drv_stats_inc(&stc_stats->burst_long_intvl_set_fail);
		return ret;
	}

	/*
	 * Configure burst parameters
	 */
	freq_mul = ((PPE_STC_CLOCK_FREQ_HZ / 1000) * burst_short_intvl);
	fal_sampling_cfg.burst_short_intvl = div_u64(freq_mul, PPE_STC_CLOCK_DIVISOR);

	ppe_drv_trace("STC burst config: short_intvl=%d ms (%d cycles)\n", burst_short_intvl, fal_sampling_cfg.burst_short_intvl);

	ret = fal_sampling_burst_cfg_set(PPE_STC_DEV_ID, &fal_sampling_cfg);
	if (ret) {
		ppe_drv_trace("STC burst configuration failed: %d\n", ret);
		ppe_drv_stats_inc(&stc_stats->burst_short_intvl_set_fail);
		return ret;
	}

	return 0;
}
EXPORT_SYMBOL(ppe_stc_burst_short_interval_set);

/*
 * ppe_stc_burst_long_interval_set()
 *	Configure STC burst long parameters
 *
 * @burst_long_intvl: Burst long interval in milliseconds
 *
 * Returns: 0 on success, error code on failure
 */
int ppe_stc_burst_long_interval_set(uint32_t burst_long_intvl)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	fal_sampling_burst_cfg_t fal_sampling_cfg;
	int ret;
	uint64_t freq_mul;

	ret = fal_sampling_burst_cfg_get(PPE_STC_DEV_ID, &fal_sampling_cfg);
	if (ret) {
		ppe_drv_trace("STC burst configuration failed: %d\n", ret);
		ppe_drv_stats_inc(&stc_stats->burst_long_intvl_set_fail);
		return ret;
	}

	/*
	 * Configure burst parameters
	 */
	freq_mul = ((PPE_STC_CLOCK_FREQ_HZ / 1000) * burst_long_intvl);
	fal_sampling_cfg.burst_long_intvl = div_u64(freq_mul, PPE_STC_CLOCK_DIVISOR);

	ppe_drv_trace("STC burst config: long_intvl=%d ms freq_mul: %lld (%d cycles)\n", burst_long_intvl, freq_mul, fal_sampling_cfg.burst_long_intvl);

	ret = fal_sampling_burst_cfg_set(PPE_STC_DEV_ID, &fal_sampling_cfg);
	if (ret) {
		ppe_drv_trace("STC burst configuration failed: %d\n", ret);
		ppe_drv_stats_inc(&stc_stats->burst_long_intvl_set_fail);
		return ret;
	}

	return 0;
}
EXPORT_SYMBOL(ppe_stc_burst_long_interval_set);

/*
 * ppe_stc_sampling_time_set_buff()
 *	Configure sampling time for buffer0 and buffer1
 *
 * @sampling_time: Sampling time in clock cycles
 *
 * Returns: 0 on success, error code on failure
 */
int ppe_stc_sampling_time_set_buff(uint32_t sampling_time)
{
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	int ret;
	uint64_t sampling_time_cycles;
	uint64_t freq_mult;
	uint64_t freq;

	/*
	 * Calculate frequency for time conversion
	 */
	freq = PPE_STC_CLOCK_FREQ_HZ / PPE_STC_CLOCK_DIVISOR;
	freq_mult = freq * sampling_time;
	sampling_time_cycles = div_u64(freq_mult, 1000);

	ppe_drv_trace("STC sampling time set: %d ms (%lld cycles)\n", sampling_time, sampling_time_cycles);

	ret = fal_sampling_time_set(PPE_STC_DEV_ID, 0, sampling_time_cycles);
	if (ret) {
		ppe_drv_trace("STC sampling time configuration failed for buffer 0: %d\n", ret);
		ppe_drv_stats_inc(&stc_stats->sampling_time_set_fail);
		return ret;
	}

	ret = fal_sampling_time_set(PPE_STC_DEV_ID, 1, sampling_time_cycles);
	if (ret) {
		ppe_drv_trace("STC sampling time configuration failed for buffer 1: %d\n", ret);
		ppe_drv_stats_inc(&stc_stats->sampling_time_set_fail);
		return ret;
	}

	return 0;
}
EXPORT_SYMBOL(ppe_stc_sampling_time_set_buff);

/*
 * ppe_stc_fls_cb_registered()
 *	Check if FLS callback is registered for stats collection
 */
bool ppe_stc_fls_cb_registered()
{
	bool cb_registered;

	spin_lock_bh(&psp.lock);
	cb_registered = psp.fls_cb_registered;
	spin_unlock_bh(&psp.lock);

	return cb_registered;
}

/*
 * ppe_stc_config()
 *	Configures PPE hardware using FAL APIs for 600ms sampling
 *
 * @ppe_stc_cfg: Pointer to the STC configuration structure
 *
 * Returns: 0 on success, negative error code on failure
 */
int ppe_stc_config()
{
	struct ppe_stc_polling_node *pspn;
	fal_sampling_ctrl_t ctrl_cfg = {0};
	struct ppe_drv *p = ppe_drv_gbl;
	struct ppe_drv_stats_stc *stc_stats = &p->stats.stc_stats;
	int ret, i;
	int allocated_nodes = 0;

	/*
	 * Control function to count statistics from L3 Header.
	 * Zero the whole struct first so unset fields (counter_overflow_flag,
	 * counter_clear_mode, comp_len, iat_shift_bit) do not contain stack
	 * garbage.  counter_clear_mode=0 means read-clear, which is required
	 * for per-window delta stats; if it lands as 1 by accident the
	 * counters never reset and every tick reads the same accumulated value.
	 */
	memset(&ctrl_cfg, 0, sizeof(ctrl_cfg));
	ctrl_cfg.counter_mode = FAL_SAMPL_CNT_IP_PKT;

	/*
	 * fal_sampling_ctrl_set() rewrites the whole CTRL7 register, so an
	 * unset iat_shift_bit would clobber the HW default with 0 and make the
	 * 14-bit IAT fields overflow after ~138us.
	 */
	ctrl_cfg.iat_shift_bit = ppe_stc_iat_shift;
	ret = fal_sampling_ctrl_set(PPE_STC_DEV_ID, &ctrl_cfg);
	if (ret) {
		ppe_drv_warn("STC sampling control failed: %d\n", ret);
		ppe_drv_stats_inc(&stc_stats->sampling_ctrl_set_fail);
		return ret;
	}

	/*
	 * Initialize spinlock before any other operations
	 */
	spin_lock_init(&psp.lock);

	spin_lock_bh(&psp.lock);

	/*
	 * Initialize all fields to zero
	 */
	INIT_LIST_HEAD(&psp.active_list);
	INIT_LIST_HEAD(&psp.available_list);
	psp.flow_count = 0;
	psp.window_enabled = false;
	psp.timer_started = false;
	psp.create_cb = NULL;
	psp.delete_cb = NULL;
	psp.stats_update_cb = NULL;
	psp.fls_cb_registered = false;

	/*
	 * Set Initial state to look at HW buffer0
	 */
	psp.state = FAL_SAMPL_BUFF0;
	hrtimer_init(&(psp.timer), CLOCK_MONOTONIC, HRTIMER_MODE_REL_SOFT);
	psp.timer.function = ppe_stc_polling_timer_callback;

	/*
	 * Match SW sampling to HW window: 600ms
	 */
	psp.sampling_time = PPE_STC_SAMPLING_TIME_MS;
	psp.index = PPE_STC_BUFF0;

	for (i = 0; i < PPE_STC_MAX_COUNTERS; i += 2) {
		pspn = kzalloc(sizeof(struct ppe_stc_polling_node), GFP_ATOMIC);
		if (!pspn) {
			ppe_drv_warn("Failed to allocate polling node %d\n", i);
			/*
			 * Continue to allocate remaining nodes
			 */
			ppe_drv_stats_inc(&stc_stats->config_node_alloc_fail);
			continue;
		}

		pspn->flow_counter_index = i;
		pspn->return_counter_index = i + 1;
		allocated_nodes++;

		list_add(&pspn->node, &psp.available_list);
	}

	if (allocated_nodes == 0) {
		ppe_drv_warn("Failed to allocate any polling nodes\n");
		ppe_drv_stats_inc(&stc_stats->config_no_nodes_fail);
		spin_unlock_bh(&psp.lock);
		return -ENOMEM;
	}

	spin_unlock_bh(&psp.lock);
	ppe_drv_info("STC configuration complete: %d counter pairs initialized\n", allocated_nodes);
	/*
	 * psp.lock is initialised and CTRL7 is programmed; allow runtime
	 * updates of the IAT shift.
	 */
	WRITE_ONCE(ppe_stc_ctrl_ready, true);
	return 0;
}
EXPORT_SYMBOL(ppe_stc_config);

/*
 * ppe_stc_deconfig()
 *	Cleanup STC resources
 *
 * Returns: 0 on success
 */
int ppe_stc_deconfig(void)
{
	struct ppe_stc_polling_node *pspn, *next;

	/*
	 * Cancel timer
	 */
	hrtimer_cancel(&psp.timer);

	/*
	 * Ensure HW window is disabled and counters cleared
	 */
	(void)fal_sampling_window_en_set(PPE_STC_DEV_ID, 0, 0);
	(void)fal_sampling_buff_status_clear(PPE_STC_DEV_ID, FAL_SAMPL_BUFF0);
	(void)fal_sampling_buff_status_clear(PPE_STC_DEV_ID, FAL_SAMPL_BUFF1);
	(void)fal_sampling_done_miss_counter_clear(PPE_STC_DEV_ID);

	spin_lock_bh(&psp.lock);

	/*
	 * Invoke delete callbacks for active flows in active_list,
	 * then move all nodes back to available_list. The nodes themselves are
	 * freed only from available_list to avoid double-free.
	 */
	list_for_each_entry_safe(pspn, next, &psp.active_list, node) {
		void *orig  = pspn->orig_fls_conn;
		void *reply = pspn->reply_fls_conn;
		pspn->orig_fls_conn  = NULL;
		pspn->reply_fls_conn = NULL;
		list_move(&pspn->node, &psp.available_list);
		if (psp.delete_cb) {
			spin_unlock_bh(&psp.lock);
			if (orig)
				psp.delete_cb(orig);
			if (reply)
				psp.delete_cb(reply);
			spin_lock_bh(&psp.lock);
		}
	}

	list_for_each_entry_safe(pspn, next, &psp.available_list, node) {
		kfree(pspn);
	}

	/*
	 * Reset all state so a subsequent ppe_stc_config() starts clean.
	 * This includes HWM thresholds, window/timing parameters, and the
	 * buffer cursor so the first tick after reconfig checks BUFF0.
	 */
	WRITE_ONCE(ppe_stc_ctrl_ready, false);
	INIT_LIST_HEAD(&psp.active_list);
	INIT_LIST_HEAD(&psp.available_list);
	psp.flow_count = 0;
	psp.window_enabled = false;
	psp.timer_started = false;
	psp.create_cb = NULL;
	psp.delete_cb = NULL;
	psp.stats_update_cb = NULL;
	psp.fls_cb_registered = false;
	psp.state = FAL_SAMPL_BUFF0;
	psp.index = PPE_STC_BUFF0;
	psp.sampling_time = PPE_STC_SAMPLING_TIME_MS;

	spin_unlock_bh(&psp.lock);

	ppe_drv_info("STC deconfigured successfully\n");

	return 0;
}
EXPORT_SYMBOL(ppe_stc_deconfig);
