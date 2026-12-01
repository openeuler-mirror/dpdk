/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 */

#ifndef _HINIC3_PMD_MML_LIB
#define _HINIC3_PMD_MML_LIB

#include <stdint.h>
#include <net/if.h>

#include "hinic3_compat.h"
#include "hinic3_pmd_mgmt.h"
#include "hinic3_pmd_nic_cfg.h"

#define MAX_ADDR_LEN	      32

enum module_name {
	SEND_TO_NPU = 1,
	SEND_TO_MPU,
	SEND_TO_SM,

	SEND_TO_HW_DRIVER,
	SEND_TO_NIC_DRIVER,
	SEND_TO_OVS_DRIVER,
	SEND_TO_ROCE_DRIVER,
	SEND_TO_TOE_DRIVER,
	SEND_TO_IWAP_DRIVER,
	SEND_TO_FC_DRIVER,
	SEND_FCOE_DRIVER,
	SEND_TO_BIFUR_DRIVER = 23,
};

struct npu_cmd_st {
	uint32_t mod : 8;
	uint32_t cmd : 8;
	uint32_t ack_type : 3;
	uint32_t direct_resp : 1;
	uint32_t len : 12;
};

struct mpu_cmd_st {
	uint32_t api_type : 8;
	uint32_t mod : 8;
	uint32_t cmd : 16;
};

struct msg_module {
	char device_name[IFNAMSIZ];
	uint32_t module;
	union {
		uint32_t msg_formate; /* for driver */
		struct npu_cmd_st npu_cmd;
		struct mpu_cmd_st mpu_cmd;
	};
	uint32_t timeout; /* for mpu/npu cmd */
	uint32_t func_idx;
	uint32_t buf_in_size;
	uint32_t buf_out_size;
	void *in_buf;
	void *out_buf;
	int bus_num;
	uint32_t lcore_id;
	uint16_t qid;
	uint16_t rsvd1;
	uint32_t rsvd2[3];
};


enum nic_driver_qpool_cmd_type {
	GET_USER_QUEUE_ID,    /**< 队列池化中获取用户态队列ID */
	DEL_USER_QUEUE_ID,    /**< 队列池化中删除用户态队列ID */
	CFG_RSS_TEMPLATE,     /**< 队列池化中申请/释放q group id以及RSS模板 */
	SET_RSS_INDIR_TBL,    /**< 队列池化中设置RSS间接表 */
	GET_KERN_DEV_DATA,    /**< 队列池化中获取rx、tx队列深度、mtu、netdev_state  */
	GET_RSS_INDIR_TBL,    /**< 队列池化中获取RSS间接表  */
};

struct cdev_msg_head {
	int status;
	u32 rsvd;
};

/* HINIC3_RSS_INDIR_SIZE is defined in hinic3_pmd_nic_cfg.h. */
struct nic_rss_indirect_tbl {
	union {
		struct {
#if defined(BYTE_ORDER) && (BYTE_ORDER == BIG_ENDIAN)
			u32 op_code : 8; /* 0:old option 1:new fdir-rss */
			u32 qgrp_id : 8; /* The value of qgrp_id must be 2048 less */
			u32 rsvd : 16;
#else
			u32 rsvd : 16;
			u32 qgrp_id : 8; /* The value of qgrp_id must be 2048 less */
			u32 op_code : 8; /* 0:old option 1:new fdir-rss */
#endif
		} bs;
		u32 value;
	} dw0;
	union {
		struct {
#if defined(BYTE_ORDER) && (BYTE_ORDER == BIG_ENDIAN)
			u32 rss_temp_id : 12;
			u32 rss_instance_id : 6;
			u32 rss_node_id : 5;
			u32 rsvd0 : 1;
			u32 rss_level : 2;
			u32 rsvd1 : 6;
#else
			u32 rsvd1 : 6;
			u32 rss_level : 2;
			u32 rsvd0 : 1;
			u32 rss_node_id : 5;
			u32 rss_instance_id : 6;
			u32 rss_temp_id : 12;
#endif
		} fdir_rss;
		u32 value;
	} dw1;
	union {
		struct {
#if defined(BYTE_ORDER) && (BYTE_ORDER == BIG_ENDIAN)
			u32 op_code : 3;
			u32 temp_id : 11;
			u32 rsvd : 18;
#else
			u32 rsvd : 18;
			u32 temp_id : 11;
			u32 op_code : 3;
#endif
		} bs;
		u32 value;
	} dw2;
	u32 rsvd0[1]; /* Make sure that 16B before entry[] */
	u16 entry[HINIC3_RSS_INDIR_SIZE];
};

enum hinic3_nic_rss_indir_tbl_op_code {
	HINIC3_NIC_SET_FDIR_RSS_INDIR_TBL = 2,
	HINIC3_NIC_GET_FDIR_RSS_INDIR_TBL = 3,
};

struct drv_cmd_rss_indir_tbl {
	union {
		struct cdev_msg_head head;
		struct {
			u16 pid;
			u16 func_id;
			u16 indir_table_size;
			u16 rsvd;
		}; /*SP230 QPOOL */
	};
	struct nic_rss_indirect_tbl rss_indir;
};

struct drv_cmd_user_queue_get {
	struct cdev_msg_head head;
	u16 qid;
	u16 local_qid;
	u16 lcore_id;
	u16 func_id;
	u32 rsvd[14];
};

struct drv_cmd_cfg_rss_temp {
	struct cdev_msg_head head;
	u16 opcode;
	u16 q_grp_id;
	u32 rsvd1[15];
};

struct drv_cmd_kernel_nic_data {
	struct cdev_msg_head head;
	u32 rx_q_depth;
	u32 tx_q_depth;
	u16 mtu;
	u16 netdev_state;
	u8 dev_addr[MAX_ADDR_LEN];
	u8 group_num;
	u8 rsvd0;
	u16 rsvd1;
	u32 rsvd[4];
};

#endif /* HINIC3_PMD_MML_LIB */
