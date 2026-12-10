/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */
#ifndef __PPE_STC_H
#define __PPE_STC_H

#include <linux/hrtimer.h>
#include <linux/spinlock.h>
#include <ppe_drv.h>
#include <ppe_drv_v4.h>
#include <ppe_drv_v6.h>

#define PPE_STC_MAX_BURSTS 10

/**
 * struct ppe_stc_fls_counter - Flow statistics counter structure
 * @matched_pkts: Packet counter
 * @matched_bytes: Bytes counter
 * @bytes_min: Minimum packet length
 * @bytes_max: Maximum packet length
 * @packet_iat_min: Minimum inter-packet arrival time
 * @packet_iat_max: Maximum inter-packet arrival time
 * @burst_oc_bytes: Bytes after 1st burst open or close
 * @burst_is_bytes: Bytes that open the burst
 * @burst_bytes: Bytes received at each burst short
 * @burst_timestamp: Timestamp of burst open or close in 4 cycles
 * @flow_timestamp: Timestamp of last packet in 4 cycles
 * @packet_iat_sum: Sum of inter-packet arrival time
 * @burst_flags: Burst flags
 */
struct ppe_stc_fls_counter {
	uint32_t matched_pkts;
	uint64_t matched_bytes;
	uint16_t bytes_min;
	uint16_t bytes_max;
	uint32_t packet_iat_min;
	uint32_t packet_iat_max;
	uint32_t burst_oc_bytes;
	uint32_t burst_is_bytes;
	uint32_t burst_bytes[PPE_STC_MAX_BURSTS];
	uint32_t burst_timestamp;
	uint32_t flow_timestamp;
	uint32_t packet_iat_sum;
	uint8_t burst_flags;
};

/**
 * struct ppe_stc_fls_data - Flow statistics data structure
 * @src_ip: Source IP address (IPv4 or IPv6)
 * @dst_ip: Destination IP address (IPv4 or IPv6)
 * @src_port: Source port
 * @dst_port: Destination port
 * @protocol: IP protocol
 * @ip_version: IP version (4 or 6)
 * @flow_cntr: Flow counter
 * @return_cntr: Return flow counter
 */
struct ppe_stc_fls_data {
	uint32_t src_ip[4];
	uint32_t dst_ip[4];
	uint16_t src_port;
	uint16_t dst_port;
	uint8_t protocol;
	uint8_t ip_version;

	struct ppe_stc_fls_counter flow_cntr;
	struct ppe_stc_fls_counter return_cntr;
};

/**
 * ppe_fls_stats_cb_t - Statistics update callback function type
 * @app_data: Application-specific data
 * @data: Pointer to flow statistics data
 */
typedef void (*ppe_fls_stats_cb_t)(void *app_data, struct ppe_stc_fls_data *data);

/**
 * ppe_fls_conn_create_t - Connection creation callback function type
 * @ip_version: IP version (4 or 6)
 * @protocol: IP protocol
 * @orig_src_ip: Original source IP address
 * @orig_src_port: Original source port
 * @orig_dest_ip: Original destination IP address
 * @orig_dest_port: Original destination port
 * @orig_conn: Pointer to store original connection handle
 * @repl_conn: Pointer to store reply connection handle
 */
typedef void (*ppe_fls_conn_create_t)(uint8_t ip_version,
					uint8_t protocol,
					uint32_t *orig_src_ip,
					uint16_t orig_src_port,
					uint32_t *orig_dest_ip,
					uint16_t orig_dest_port,
					void **orig_conn,
					void **repl_conn);

/**
 * ppe_fls_conn_delete_t - Connection deletion callback function type
 * @conn: Connection handle to delete
 */
typedef void (*ppe_fls_conn_delete_t)(void *conn);

/**
 * ppe_stc_unregister() - Unregister flow statistics callbacks with PPE
 */
void ppe_stc_unregister(void);

/**
 * ppe_stc_register() - Register flow statistics callbacks with PPE
 * @create_cb: Connection creation callback
 * @delete_cb: Connection deletion callback
 * @stats_update_cb: Statistics update callback
 */
void ppe_stc_register(ppe_fls_conn_create_t create_cb,
		      ppe_fls_conn_delete_t delete_cb,
		      ppe_fls_stats_cb_t stats_update_cb);

/**
 * ppe_stc_deconfig() - Deconfigure STC hardware and release its resources
 *
 * Returns: 0 on success, negative error code on failure
 */
int ppe_stc_deconfig(void);

/**
 * ppe_stc_config() - Configure STC hardware
 *
 * Returns: 0 on success, negative error code on failure
 */
int ppe_stc_config(void);

/**
 * ppe_stc_burst_threshold_set() - Configure STC burst threshold
 * @burst_threshold: Burst threshold value in milliseconds
 *
 * Returns: 0 on success, error code on failure
 */
int ppe_stc_burst_threshold_set(uint32_t burst_threshold);

/**
 * ppe_stc_burst_short_interval_set() - Configure STC burst short interval
 * @burst_short_intvl: Burst short interval in milliseconds
 *
 * Returns: 0 on success, error code on failure
 */
int ppe_stc_burst_short_interval_set(uint32_t burst_short_intvl);

/**
 * ppe_stc_burst_long_interval_set() - Configure STC burst long interval
 * @burst_long_intvl: Burst long interval in milliseconds
 *
 * Returns: 0 on success, error code on failure
 */
int ppe_stc_burst_long_interval_set(uint32_t burst_long_intvl);

/**
 * ppe_stc_sampling_time_set_buff() - Configure sampling time for buffers
 * @sampling_time_cycles: Sampling time in clock cycles
 *
 * Returns: 0 on success, error code on failure
 */
int ppe_stc_sampling_time_set_buff(uint32_t sampling_time_cycles);

/**
 * ppe_stc_evict_sawf_counter() - Evict SAWF counter for classified flows
 * @orig_conn: FLS connection passed as opaque
 *
 * Returns: None
 */
void ppe_stc_evict_sawf_counter(void *orig_conn);
#endif /* __PPE_STC_H */
