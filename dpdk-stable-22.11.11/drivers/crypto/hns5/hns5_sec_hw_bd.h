/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Huawei Technologies Co., Ltd
 *
 * SEC hardware descriptor layout, taken from the vendor SDK headers
 * udrv/hidrv/sec/hidrv_sec_bd.h and hidrv_sec_mbuf.h and trimmed to the
 * descriptor variants this PMD uses. The BSP does not expose the layout, so
 * building a descriptor in place needs the bitfield definitions here.
 */

#ifndef HNS5_SEC_HW_BD_H
#define HNS5_SEC_HW_BD_H

/* sec bd info */
struct sec_ppe_header {
    /* word0 */
    uint32_t pre_vaddr_l;

    /* word 1 */
    uint32_t pre_vaddr_h : 16;
    uint32_t pre_vaddr_rsv : 16;

    /* word 2 */
    uint32_t next_addr_l;

    /* word 3 */
    uint32_t next_addr_h : 16;
    uint32_t next_addr_rsv : 16;

    /* word 4 */
    uint32_t ref_itself_addr_l; // ppe_bd地址

    /* word 5 */
    uint32_t ref_itself_addr_h : 16;
    uint32_t ref_itself_addr_rsv : 16;

    /* word 6 */
    uint32_t data_length : 16;
    uint32_t data_offset : 16;

    /* word 7 */
    uint32_t dsc_len : 4;
    uint32_t t_tag_value : 6;
    uint32_t t_len : 6;
    uint32_t chain_offset : 16;
}__attribute__ ((packed));

struct sec_poe_qm_comm_bd {
    /* word */
    uint32_t bd_type : 4;
    uint32_t bd_ivld : 1;
    uint32_t scene : 4;
    uint32_t de : 2;
    uint32_t src_addr_type : 3;
    uint32_t dst_addr_type : 3;
    uint32_t mac_addr_type : 3;
    uint32_t rsv_10 : 12;

    /* word */
    uint32_t cipher : 2;
    uint32_t ci_gen : 2;
    uint32_t c_icv_len : 6;
    uint32_t c_width : 3;
    uint32_t ckey_len : 3;
    uint32_t c_mode : 4;
    uint32_t c_alg : 4;
    uint32_t nonce_len : 4;
    uint32_t rsv : 1;
    uint32_t cal_iv_addr_en : 1;
    uint32_t seq : 1;
    uint32_t rsv_11 : 1;
} __attribute__ ((packed));

struct sec_poe_bd {
    /* word 0 - 7 */
    struct sec_ppe_header ppe_header;

    /* word 8 */
    uint32_t rsv_8 : 6;
    uint32_t err_vqi : 10;
    uint32_t err_vqi_rsv : 2;
    uint32_t vqi : 10;
    uint32_t vqi_rsv : 2;
    uint32_t location : 2;

    /* word 9 */
    uint32_t order_tag_value : 24;
    uint32_t order_type : 2;
    uint32_t order_rsv : 5;
    uint32_t rsv_9 : 1;

    /* word 10 ~ word 11 */
    struct sec_poe_qm_comm_bd pqc_bd;
} __attribute__ ((packed));

struct sec_bd_common {
    /* word 12 ~ word 13 */
    uint32_t cipher_key_addr_l; /* 加解密密钥存放起始低32位地址，支持按字节对齐 */
    uint32_t cipher_key_addr_h; /* 加解密密钥存放起始高32位地址，支持按字节对齐 */

    /* word 14 */
    uint32_t auth : 2; /* 认证使能信息 0x0:不做认证 0x1:SEC认证的MAC值写到外部DDR/Cache中
                          0x2:SEC认证的MAC值与指定地址的MAC值进行校验 */
    uint32_t ai_gen : 2; /* 认证IVIN的获取方式 0x0:使用内置的IVIN（除AES-GMAC以外的认证算法才可以选用）
                            0x1:从Auth_IVIN_Addr读取需要的完整的IVIN
                            0x2: 认证方向从相应地址处读取随机数，用以组成IVIN；所操作的地址的参见Cal_IV_Addr_En描述；
                           （只有AES-GMAC算法才可能选用）
                            0x3:认证方向从TRNG取得组成IVIN所需的随机数，并将随机数写出至相应地址处，
                            解认证方向相应地址处读取随机数，用以组成IVIN；所操作的地址的参见Cal_IV_Addr_En描述；
                           （只有AES-GMAC算法才可能选用) */
    uint32_t mac_len : 5;
    uint32_t akey_len : 6;
    uint32_t a_alg : 6;
    uint32_t key_sel : 4;
    uint32_t update : 1;
    uint32_t rsv_14 : 6;

    /* word 15 */
    union {
        uint32_t salt;
        struct {
            uint32_t salt_31_24 : 8;
            uint32_t salt_23_16 : 8;
            uint32_t salt_15_8 : 8;
            uint32_t salt_7_0 : 8;
        };
    };

    /* word 16 */
    uint32_t auth_src_offset : 16;
    uint32_t cipher_src_offset : 16;

    /* word 17 */
    uint32_t auth_len : 24;
    uint32_t auth_key_offset : 8; /* 用来表示Auth_Key_ADDR相对Cipher_Key_Addr的偏移，单位为128Byte */

    /* word 18 */
    uint32_t cipher_len : 24;
    uint32_t auth_ivin_offset : 8; /* 用来表示Auth_IVIN_ADDR相对Cipher_IVIN_Addr的偏移，单位为128Byte */

    /* word 19 ~ word 20 */
    uint32_t data_dst_addr_l;
    uint32_t data_dst_addr_h;

    /* word 21 ~ word 22 */
    uint32_t mac_addr_l;
    uint32_t mac_addr_h;
} __attribute__ ((packed));

struct sec_qm_bd {
    /* word 0 ~ word 1 */
    struct sec_poe_qm_comm_bd pqc_bd;

    /* word 2 ~ word 3 */
    uint32_t tag_l;
    uint32_t tag_h;

    /* word 4 ~ word 5 */
    uint32_t data_src_addr_l;
    uint32_t data_src_addr_h;

    /* word 6 ~ word 7 */
    uint32_t auth_key_addr_l;
    uint32_t auth_key_addr_h;

    /* word 8 ~ word 11 */
    uint32_t auth_ivin_addr_l;
    uint32_t auth_ivin_addr_h;
    uint32_t rsv_10;
    uint32_t rsv_11;
} __attribute__ ((packed));


struct sec_bd_ipsec {
    /* word 23 ~ word 24 */
    uint32_t cipher_ivin_addr_l;
    uint32_t cipher_ivin_addr_h;

    /* word 25 */
    uint32_t c_s : 2;
    uint32_t deal_esp_ah : 4;
    uint32_t protocol_type : 4;
    uint32_t mode : 2;
    uint32_t ip_type : 2;
    uint32_t mac_sel : 1;
    uint32_t rsv_25 : 1;
    uint32_t next_header : 8;
    uint32_t padding_len : 8;

    /* word 26 */
    uint32_t iv_offset : 16;
    uint32_t rsv_26 : 16;

    /* word 27 */
    uint32_t cs_ip_header_offset : 16;
    uint32_t cs_udp_header_offset : 16;
} __attribute__ ((packed));

struct sec_bd_write_back {
    /* word 28 */
    uint32_t done : 1;
    uint32_t icv : 3;
    uint32_t csc : 3;
    uint32_t flag : 3;
    uint32_t rsv_28 : 6;
    uint32_t error_type : 8;
    uint32_t warning_type : 8;

    /* word 29 */
    union {
        uint32_t mac_i;
        struct {
            uint32_t mac_i_31_24 : 8;
            uint32_t mac_i_23_16 : 8;
            uint32_t mac_i_15_8 : 8;
            uint32_t mac_i_7_0 : 8;
        };
    };

    /* word 30 */
    union {
        struct {
            uint32_t check_sum_i : 16;
            uint32_t rsv_30 : 16;
        };

        struct {
            uint32_t tls_1p3_type_back : 8;
            uint32_t rsv_tls_30 : 8;
            uint32_t padding_len_1p3_back : 16;
        };
    };
    /* word 31 */
    uint32_t counter;
} __attribute__ ((packed));

struct sec_bd {
    /* word0 - word11 */
    union {
        struct sec_poe_bd poe_bd; //48
        struct sec_qm_bd qm_bd;
    };

    /* word12 - word 22 */
    struct sec_bd_common common_bd; //44

    /* word 23 - word 27 */
    struct sec_bd_ipsec ipsec_bd;//20
    /* word 28 - word 31 */
    struct sec_bd_write_back write_back_bd;//16
} __attribute__ ((packed));


#endif /* HNS5_SEC_HW_BD_H */
