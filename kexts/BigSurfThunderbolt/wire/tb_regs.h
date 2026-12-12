/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Thunderbolt driver - Port/Switch config area registers
 *
 * Every thunderbolt device consists (logically) of a switch with multiple
 * ports. Every port contains up to four config regions (HOPS, PORT, SWITCH,
 * COUNTERS) which are used to configure the device.
 *
 * Copyright (c) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2018, Intel Corporation
 */

// Router, adapter, and HopID table fields used for config reads and connection management.
// Linux c03c1a14507d, drivers/thunderbolt/tb_regs.h.
#pragma once

#include <stdint.h>

namespace bstb { namespace wire {

constexpr uint32_t TB_ROUTE_SHIFT = 8; /* number of bits in a port entry of a route */
constexpr uint32_t TB_MAX_CONFIG_RW_LENGTH = 60;

enum tb_switch_cap : uint32_t {
	TB_SWITCH_CAP_TMU		= 0x03,
	TB_SWITCH_CAP_VSE		= 0x05,
};

enum tb_switch_vse_cap : uint32_t {
	TB_VSE_CAP_PLUG_EVENTS		= 0x01, /* also EEPROM */
	TB_VSE_CAP_TIME2		= 0x03,
	TB_VSE_CAP_CP_LP		= 0x04,
	TB_VSE_CAP_LINK_CONTROLLER	= 0x06, /* also IECS */
};

enum tb_port_cap : uint32_t {
	TB_PORT_CAP_PHY			= 0x01,
	TB_PORT_CAP_POWER		= 0x02,
	TB_PORT_CAP_TIME1		= 0x03,
	TB_PORT_CAP_ADAP		= 0x04,
	TB_PORT_CAP_VSE			= 0x05,
	TB_PORT_CAP_USB4		= 0x06,
};

enum tb_port_state : uint32_t {
	TB_PORT_DISABLED	= 0, /* tb_cap_phy.disable == 1 */
	TB_PORT_CONNECTING	= 1, /* retry */
	TB_PORT_UP		= 2,
	TB_PORT_TX_CL0S		= 3,
	TB_PORT_RX_CL0S		= 4,
	TB_PORT_CL1		= 5,
	TB_PORT_CL2		= 6,
	TB_PORT_UNPLUGGED	= 7,
};

/* capability headers */

struct tb_cap_basic {
	uint8_t next;
	/* enum tb_cap cap:8; prevent "narrower than values of its type" */
	uint8_t cap; /* if cap == 0x05 then we have a extended capability */
} __attribute__((packed));

/**
 * struct tb_cap_extended_short - Switch extended short capability
 * @next: Pointer to the next capability. If @next and @length are zero
 *	  then we have a long cap.
 * @cap: Base capability ID (see &enum tb_switch_cap)
 * @vsec_id: Vendor specific capability ID (see &enum switch_vse_cap)
 * @length: Length of this capability
 */
struct tb_cap_extended_short {
	uint8_t next;
	uint8_t cap;
	uint8_t vsec_id;
	uint8_t length;
} __attribute__((packed));

/**
 * struct tb_cap_extended_long - Switch extended long capability
 * @zero1: This field should be zero
 * @cap: Base capability ID (see &enum tb_switch_cap)
 * @vsec_id: Vendor specific capability ID (see &enum switch_vse_cap)
 * @zero2: This field should be zero
 * @next: Pointer to the next capability
 * @length: Length of this capability
 */
struct tb_cap_extended_long {
	uint8_t zero1;
	uint8_t cap;
	uint8_t vsec_id;
	uint8_t zero2;
	uint16_t next;
	uint16_t length;
} __attribute__((packed));

/**
 * struct tb_cap_any - Structure capable of holding every capability
 * @basic: Basic capability
 * @extended_short: Vendor specific capability
 * @extended_long: Vendor specific extended capability
 */
struct tb_cap_any {
	union {
		struct tb_cap_basic basic;
		struct tb_cap_extended_short extended_short;
		struct tb_cap_extended_long extended_long;
	};
} __attribute__((packed));


struct tb_cap_link_controller {
	struct tb_cap_extended_long cap_header;
	uint32_t count:4; /* number of link controllers */
	uint32_t unknown1:4;
	uint32_t base_offset:8; /*
			    * offset (into this capability) of the configuration
			    * area of the first link controller
			    */
	uint32_t length:12; /* link controller configuration area length */
	uint32_t unknown2:4; /* TODO check that length is correct */
} __attribute__((packed));

struct tb_cap_phy {
	struct tb_cap_basic cap_header;
	uint32_t unknown1:16;
	uint32_t unknown2:14;
	bool disable:1;
	uint32_t unknown3:11;
	enum tb_port_state state:4;
	uint32_t unknown4:2;
} __attribute__((packed));

struct tb_eeprom_ctl {
	bool fl_sk:1; /* send pulse to transfer one bit */
	bool fl_cs:1; /* set to 0 before access */
	bool fl_di:1; /* to eeprom */
	bool fl_do:1; /* from eeprom */
	bool bit_banging_enable:1; /* set to 1 before access */
	bool not_present:1; /* should be 0 */
	bool unknown1:1;
	bool present:1; /* should be 1 */
	uint32_t unknown2:24;
} __attribute__((packed));

struct tb_cap_plug_events {
	struct tb_cap_extended_short cap_header;
	uint32_t __unknown1:2; /* VSC_CS_1 */
	uint32_t plug_events:5; /* VSC_CS_1 */
	uint32_t __unknown2:25; /* VSC_CS_1 */
	uint32_t vsc_cs_2;
	uint32_t vsc_cs_3;
	struct tb_eeprom_ctl eeprom_ctl;
	uint32_t __unknown5[7]; /* VSC_CS_5 -> VSC_CS_11 */
	uint32_t drom_offset; /* VSC_CS_12: 32 bit register, but eeprom addresses are 16 bit */
} __attribute__((packed));

/* device headers */

/* Present on port 0 in TB_CFG_SWITCH at address zero. */
struct tb_regs_switch_header {
	/* DWORD 0 */
	uint16_t vendor_id;
	uint16_t device_id;
	/* DWORD 1 */
	uint32_t first_cap_offset:8;
	uint32_t upstream_port_number:6;
	uint32_t max_port_number:6;
	uint32_t depth:3;
	uint32_t __unknown1:1;
	uint32_t revision:8;
	/* DWORD 2 */
	uint32_t route_lo;
	/* DWORD 3 */
	uint32_t route_hi:31;
	bool enabled:1;
	/* DWORD 4 */
	uint32_t plug_events_delay:8; /*
				  * RW, pause between plug events in
				  * milliseconds.
				  */
	uint32_t cmuv:8;
	uint32_t __unknown4:8;
	uint32_t thunderbolt_version:8;
} __attribute__((packed));

/* Used with the router thunderbolt_version */
constexpr uint32_t USB4_VERSION_MAJOR_MASK = 0xe0U;

constexpr uint32_t ROUTER_CS_1 = 0x01;
constexpr uint32_t ROUTER_CS_3 = 0x03;
constexpr uint32_t ROUTER_CS_3_V = 1U << 31;
constexpr uint32_t ROUTER_CS_4 = 0x04;
/* Used with the router cmuv field */
constexpr uint32_t ROUTER_CS_4_CMUV_V1 = 0x10;
constexpr uint32_t ROUTER_CS_4_CMUV_V2 = 0x20;
constexpr uint32_t ROUTER_CS_5 = 0x05;
constexpr uint32_t ROUTER_CS_5_SLP = 1U << 0;
constexpr uint32_t ROUTER_CS_5_WOP = 1U << 1;
constexpr uint32_t ROUTER_CS_5_WOU = 1U << 2;
constexpr uint32_t ROUTER_CS_5_WOD = 1U << 3;
constexpr uint32_t ROUTER_CS_5_CNS = 1U << 23;
constexpr uint32_t ROUTER_CS_5_PTO = 1U << 24;
constexpr uint32_t ROUTER_CS_5_UTO = 1U << 25;
constexpr uint32_t ROUTER_CS_5_HCO = 1U << 26;
constexpr uint32_t ROUTER_CS_5_CV = 1U << 31;
constexpr uint32_t ROUTER_CS_6 = 0x06;
constexpr uint32_t ROUTER_CS_6_SLPR = 1U << 0;
constexpr uint32_t ROUTER_CS_6_TNS = 1U << 1;
constexpr uint32_t ROUTER_CS_6_WOPS = 1U << 2;
constexpr uint32_t ROUTER_CS_6_WOUS = 1U << 3;
constexpr uint32_t ROUTER_CS_6_HCI = 1U << 18;
constexpr uint32_t ROUTER_CS_6_RR = 1U << 24;
constexpr uint32_t ROUTER_CS_6_CR = 1U << 25;
constexpr uint32_t ROUTER_CS_7 = 0x07;
constexpr uint32_t ROUTER_CS_9 = 0x09;
constexpr uint32_t ROUTER_CS_25 = 0x19;
constexpr uint32_t ROUTER_CS_26 = 0x1a;
constexpr uint32_t ROUTER_CS_26_OPCODE_MASK = 0xffffU;
constexpr uint32_t ROUTER_CS_26_STATUS_MASK = 0x3f000000U;
constexpr uint32_t ROUTER_CS_26_STATUS_SHIFT = 24;
constexpr uint32_t ROUTER_CS_26_ONS = 1U << 30;
constexpr uint32_t ROUTER_CS_26_OV = 1U << 31;

/* USB4 router operations opcodes */
enum usb4_switch_op : uint32_t {
	USB4_SWITCH_OP_QUERY_DP_RESOURCE = 0x10,
	USB4_SWITCH_OP_ALLOC_DP_RESOURCE = 0x11,
	USB4_SWITCH_OP_DEALLOC_DP_RESOURCE = 0x12,
	USB4_SWITCH_OP_DROM_READ = 0x24,
	USB4_SWITCH_OP_BUFFER_ALLOC = 0x33,
};

/* Router TMU configuration */
constexpr uint32_t TMU_RTR_CS_0 = 0x00;
constexpr uint32_t TMU_RTR_CS_0_FREQ_WIND_MASK = 0x7ff0000U;
constexpr uint32_t TMU_RTR_CS_0_TD = 1U << 27;
constexpr uint32_t TMU_RTR_CS_0_UCAP = 1U << 30;
constexpr uint32_t TMU_RTR_CS_1 = 0x01;
constexpr uint32_t TMU_RTR_CS_1_LOCAL_TIME_NS_MASK = 0xffff0000U;
constexpr uint32_t TMU_RTR_CS_1_LOCAL_TIME_NS_SHIFT = 16;
constexpr uint32_t TMU_RTR_CS_3 = 0x03;
constexpr uint32_t TMU_RTR_CS_3_LOCAL_TIME_NS_MASK = 0xffffU;
constexpr uint32_t TMU_RTR_CS_3_TS_PACKET_INTERVAL_MASK = 0xffff0000U;
constexpr uint32_t TMU_RTR_CS_3_TS_PACKET_INTERVAL_SHIFT = 16;
constexpr uint32_t TMU_RTR_CS_15 = 0x0f;
constexpr uint32_t TMU_RTR_CS_15_FREQ_AVG_MASK = 0x3fU;
constexpr uint32_t TMU_RTR_CS_15_DELAY_AVG_MASK = 0xfc0U;
constexpr uint32_t TMU_RTR_CS_15_OFFSET_AVG_MASK = 0x3f000U;
constexpr uint32_t TMU_RTR_CS_15_ERROR_AVG_MASK = 0xfc0000U;
constexpr uint32_t TMU_RTR_CS_18 = 0x12;
constexpr uint32_t TMU_RTR_CS_18_DELTA_AVG_CONST_MASK = 0xff0000U;
constexpr uint32_t TMU_RTR_CS_22 = 0x16;
constexpr uint32_t TMU_RTR_CS_24 = 0x18;
constexpr uint32_t TMU_RTR_CS_25 = 0x19;

enum tb_port_type : uint32_t {
	TB_TYPE_INACTIVE	= 0x000000,
	TB_TYPE_PORT		= 0x000001,
	TB_TYPE_NHI		= 0x000002,
	TB_TYPE_DP_HDMI_IN	= 0x0e0101,
	TB_TYPE_DP_HDMI_OUT	= 0x0e0102,
	TB_TYPE_PCIE_DOWN	= 0x100101,
	TB_TYPE_PCIE_UP		= 0x100102,
	TB_TYPE_USB3_DOWN	= 0x200101,
	TB_TYPE_USB3_UP		= 0x200102,
};

/* Present on every port in TB_CF_PORT at address zero. */
struct tb_regs_port_header {
	/* DWORD 0 */
	uint16_t vendor_id;
	uint16_t device_id;
	/* DWORD 1 */
	uint32_t first_cap_offset:8;
	uint32_t max_counters:11;
	uint32_t counters_support:1;
	uint32_t __unknown1:4;
	uint32_t revision:8;
	/* DWORD 2 */
	enum tb_port_type type:24;
	uint32_t thunderbolt_version:8;
	/* DWORD 3 */
	uint32_t __unknown2:20;
	uint32_t port_number:6;
	uint32_t __unknown3:6;
	/* DWORD 4 */
	uint32_t nfc_credits;
	/* DWORD 5 */
	uint32_t max_in_hop_id:11;
	uint32_t max_out_hop_id:11;
	uint32_t __unknown4:10;
	/* DWORD 6 */
	uint32_t __unknown5;
	/* DWORD 7 */
	uint32_t __unknown6;

} __attribute__((packed));


/* Basic adapter configuration registers */
constexpr uint32_t ADP_CS_4 = 0x04;
constexpr uint32_t ADP_CS_4_NFC_BUFFERS_MASK = 0x3ffU;
constexpr uint32_t ADP_CS_4_TOTAL_BUFFERS_MASK = 0x3ff00000U;
constexpr uint32_t ADP_CS_4_TOTAL_BUFFERS_SHIFT = 20;
constexpr uint32_t ADP_CS_4_LCK = 1U << 31;
constexpr uint32_t ADP_CS_5 = 0x05;
constexpr uint32_t ADP_CS_5_DHP = 1U << 31;

/* TMU adapter registers */
constexpr uint32_t TMU_ADP_CS_3 = 0x03;
constexpr uint32_t TMU_ADP_CS_3_UDM = 1U << 29;
constexpr uint32_t TMU_ADP_CS_6 = 0x06;
constexpr uint32_t TMU_ADP_CS_6_DTS = 1U << 1;
constexpr uint32_t TMU_ADP_CS_8 = 0x08;
constexpr uint32_t TMU_ADP_CS_8_REPL_TIMEOUT_MASK = 0x7fffU;
constexpr uint32_t TMU_ADP_CS_8_EUDM = 1U << 15;
constexpr uint32_t TMU_ADP_CS_8_REPL_THRESHOLD_MASK = 0x3ff0000U;
constexpr uint32_t TMU_ADP_CS_9 = 0x09;
constexpr uint32_t TMU_ADP_CS_9_REPL_N_MASK = 0xffU;
constexpr uint32_t TMU_ADP_CS_9_DIRSWITCH_N_MASK = 0xff00U;
constexpr uint32_t TMU_ADP_CS_9_ADP_TS_INTERVAL_MASK = 0xffff0000U;

/* Lane adapter registers */
constexpr uint32_t LANE_ADP_CS_0 = 0x00;
constexpr uint32_t LANE_ADP_CS_0_SUPPORTED_WIDTH_MASK = 0x3f00000U;
constexpr uint32_t LANE_ADP_CS_0_SUPPORTED_WIDTH_SHIFT = 20;
constexpr uint32_t LANE_ADP_CS_0_SUPPORTED_WIDTH_DUAL = 0x2;
constexpr uint32_t LANE_ADP_CS_0_CL0S_SUPPORT = 1U << 26;
constexpr uint32_t LANE_ADP_CS_0_CL1_SUPPORT = 1U << 27;
constexpr uint32_t LANE_ADP_CS_0_CL2_SUPPORT = 1U << 28;
constexpr uint32_t LANE_ADP_CS_1 = 0x01;
constexpr uint32_t LANE_ADP_CS_1_TARGET_WIDTH_MASK = 0x30U;
constexpr uint32_t LANE_ADP_CS_1_TARGET_WIDTH_SHIFT = 4;
constexpr uint32_t LANE_ADP_CS_1_TARGET_WIDTH_SINGLE = 0x1;
constexpr uint32_t LANE_ADP_CS_1_TARGET_WIDTH_DUAL = 0x3;
constexpr uint32_t LANE_ADP_CS_1_TARGET_WIDTH_ASYM_MASK = 0xc0U;
constexpr uint32_t LANE_ADP_CS_1_TARGET_WIDTH_ASYM_TX = 0x1;
constexpr uint32_t LANE_ADP_CS_1_TARGET_WIDTH_ASYM_RX = 0x2;
constexpr uint32_t LANE_ADP_CS_1_TARGET_WIDTH_ASYM_DUAL = 0x0;
constexpr uint32_t LANE_ADP_CS_1_CL0S_ENABLE = 1U << 10;
constexpr uint32_t LANE_ADP_CS_1_CL1_ENABLE = 1U << 11;
constexpr uint32_t LANE_ADP_CS_1_CL2_ENABLE = 1U << 12;
constexpr uint32_t LANE_ADP_CS_1_LD = 1U << 14;
constexpr uint32_t LANE_ADP_CS_1_LB = 1U << 15;
constexpr uint32_t LANE_ADP_CS_1_CURRENT_SPEED_MASK = 0xf0000U;
constexpr uint32_t LANE_ADP_CS_1_CURRENT_SPEED_SHIFT = 16;
constexpr uint32_t LANE_ADP_CS_1_CURRENT_SPEED_GEN2 = 0x8;
constexpr uint32_t LANE_ADP_CS_1_CURRENT_SPEED_GEN3 = 0x4;
constexpr uint32_t LANE_ADP_CS_1_CURRENT_SPEED_GEN4 = 0x2;
constexpr uint32_t LANE_ADP_CS_1_CURRENT_WIDTH_MASK = 0x3f00000U;
constexpr uint32_t LANE_ADP_CS_1_CURRENT_WIDTH_SHIFT = 20;
constexpr uint32_t LANE_ADP_CS_1_PMS = 1U << 30;

/* USB4 port registers */
constexpr uint32_t PORT_CS_18 = 0x12;
constexpr uint32_t PORT_CS_18_BE = 1U << 8;
constexpr uint32_t PORT_CS_18_TCM = 1U << 9;
constexpr uint32_t PORT_CS_18_CPS = 1U << 10;
constexpr uint32_t PORT_CS_18_WOCS = 1U << 16;
constexpr uint32_t PORT_CS_18_WODS = 1U << 17;
constexpr uint32_t PORT_CS_18_WOU4S = 1U << 18;
constexpr uint32_t PORT_CS_18_CSA = 1U << 22;
constexpr uint32_t PORT_CS_18_TIP = 1U << 24;
constexpr uint32_t PORT_CS_19 = 0x13;
constexpr uint32_t PORT_CS_19_DPR = 1U << 0;
constexpr uint32_t PORT_CS_19_PC = 1U << 3;
constexpr uint32_t PORT_CS_19_PID = 1U << 4;
constexpr uint32_t PORT_CS_19_WOC = 1U << 16;
constexpr uint32_t PORT_CS_19_WOD = 1U << 17;
constexpr uint32_t PORT_CS_19_WOU4 = 1U << 18;
constexpr uint32_t PORT_CS_19_START_ASYM = 1U << 24;

/* DisplayPort adapter registers */
constexpr uint32_t ADP_DP_CS_0 = 0x00;
constexpr uint32_t ADP_DP_CS_0_VIDEO_HOPID_MASK = 0x7ff0000U;
constexpr uint32_t ADP_DP_CS_0_VIDEO_HOPID_SHIFT = 16;
constexpr uint32_t ADP_DP_CS_0_AE = 1U << 30;
constexpr uint32_t ADP_DP_CS_0_VE = 1U << 31;
constexpr uint32_t ADP_DP_CS_1_AUX_TX_HOPID_MASK = 0x7ffU;
constexpr uint32_t ADP_DP_CS_1_AUX_RX_HOPID_MASK = 0x3ff800U;
constexpr uint32_t ADP_DP_CS_1_AUX_RX_HOPID_SHIFT = 11;
constexpr uint32_t ADP_DP_CS_2 = 0x02;
constexpr uint32_t ADP_DP_CS_2_NRD_MLC_MASK = 0x7U;
constexpr uint32_t ADP_DP_CS_2_HPD = 1U << 6;
constexpr uint32_t ADP_DP_CS_2_NRD_MLR_MASK = 0x380U;
constexpr uint32_t ADP_DP_CS_2_NRD_MLR_SHIFT = 7;
constexpr uint32_t ADP_DP_CS_2_CA = 1U << 10;
constexpr uint32_t ADP_DP_CS_2_GR_MASK = 0x1800U;
constexpr uint32_t ADP_DP_CS_2_GR_SHIFT = 11;
constexpr uint32_t ADP_DP_CS_2_GR_0_25G = 0x0;
constexpr uint32_t ADP_DP_CS_2_GR_0_5G = 0x1;
constexpr uint32_t ADP_DP_CS_2_GR_1G = 0x2;
constexpr uint32_t ADP_DP_CS_2_GROUP_ID_MASK = 0xe000U;
constexpr uint32_t ADP_DP_CS_2_GROUP_ID_SHIFT = 13;
constexpr uint32_t ADP_DP_CS_2_CM_ID_MASK = 0xf0000U;
constexpr uint32_t ADP_DP_CS_2_CM_ID_SHIFT = 16;
constexpr uint32_t ADP_DP_CS_2_CMMS = 1U << 20;
constexpr uint32_t ADP_DP_CS_2_ESTIMATED_BW_MASK = 0xff000000U;
constexpr uint32_t ADP_DP_CS_2_ESTIMATED_BW_SHIFT = 24;
constexpr uint32_t DP_LOCAL_CAP = 0x04;
constexpr uint32_t DP_REMOTE_CAP = 0x05;
/* For DP IN adapter */
constexpr uint32_t DP_STATUS = 0x06;
constexpr uint32_t DP_STATUS_ALLOCATED_BW_MASK = 0xff000000U;
constexpr uint32_t DP_STATUS_ALLOCATED_BW_SHIFT = 24;
/* For DP OUT adapter */
constexpr uint32_t DP_STATUS_CTRL = 0x06;
constexpr uint32_t DP_STATUS_CTRL_CMHS = 1U << 25;
constexpr uint32_t DP_STATUS_CTRL_UF = 1U << 26;
constexpr uint32_t DP_COMMON_CAP = 0x07;
constexpr uint32_t ADP_DP_CS_3 = 0x03;
constexpr uint32_t ADP_DP_CS_3_HPDC = 1U << 9;
/* Only if DP IN supports BW allocation mode */
constexpr uint32_t ADP_DP_CS_8 = 0x08;
constexpr uint32_t ADP_DP_CS_8_REQUESTED_BW_MASK = 0xffU;
constexpr uint32_t ADP_DP_CS_8_DPME = 1U << 30;
constexpr uint32_t ADP_DP_CS_8_DR = 1U << 31;

/*
 * DP_COMMON_CAP offsets work also for DP_LOCAL_CAP and DP_REMOTE_CAP
 * with exception of DPRX done.
 */
constexpr uint32_t DP_COMMON_CAP_RATE_MASK = 0xf00U;
constexpr uint32_t DP_COMMON_CAP_RATE_SHIFT = 8;
constexpr uint32_t DP_COMMON_CAP_RATE_RBR = 0x0;
constexpr uint32_t DP_COMMON_CAP_RATE_HBR = 0x1;
constexpr uint32_t DP_COMMON_CAP_RATE_HBR2 = 0x2;
constexpr uint32_t DP_COMMON_CAP_RATE_HBR3 = 0x3;
constexpr uint32_t DP_COMMON_CAP_LANES_MASK = 0x7000U;
constexpr uint32_t DP_COMMON_CAP_LANES_SHIFT = 12;
constexpr uint32_t DP_COMMON_CAP_1_LANE = 0x0;
constexpr uint32_t DP_COMMON_CAP_2_LANES = 0x1;
constexpr uint32_t DP_COMMON_CAP_4_LANES = 0x2;
constexpr uint32_t DP_COMMON_CAP_UHBR10 = 1U << 17;
constexpr uint32_t DP_COMMON_CAP_UHBR20 = 1U << 18;
constexpr uint32_t DP_COMMON_CAP_UHBR13_5 = 1U << 19;
constexpr uint32_t DP_COMMON_CAP_LTTPR_NS = 1U << 27;
constexpr uint32_t DP_COMMON_CAP_BW_MODE = 1U << 28;
constexpr uint32_t DP_COMMON_CAP_DPRX_DONE = 1U << 31;

/* PCIe adapter registers */
constexpr uint32_t ADP_PCIE_CS_0 = 0x00;
constexpr uint32_t ADP_PCIE_CS_0_LTSSM_MASK = 0x1e000000U;
constexpr uint32_t ADP_PCIE_CS_0_PE = 1U << 31;
constexpr uint32_t ADP_PCIE_CS_1 = 0x01;
constexpr uint32_t ADP_PCIE_CS_1_EE = 1U << 0;

enum tb_pcie_ltssm_state : uint32_t {
	USB4_PCIE_LTSSM_DETECT,
};

/* USB adapter registers */
constexpr uint32_t ADP_USB3_CS_0 = 0x00;
constexpr uint32_t ADP_USB3_CS_0_V = 1U << 30;
constexpr uint32_t ADP_USB3_CS_0_PE = 1U << 31;
constexpr uint32_t ADP_USB3_CS_1 = 0x01;
constexpr uint32_t ADP_USB3_CS_1_CUBW_MASK = 0xfffU;
constexpr uint32_t ADP_USB3_CS_1_CDBW_MASK = 0xfff000U;
constexpr uint32_t ADP_USB3_CS_1_CDBW_SHIFT = 12;
constexpr uint32_t ADP_USB3_CS_1_HCA = 1U << 31;
constexpr uint32_t ADP_USB3_CS_2 = 0x02;
constexpr uint32_t ADP_USB3_CS_2_AUBW_MASK = 0xfffU;
constexpr uint32_t ADP_USB3_CS_2_ADBW_MASK = 0xfff000U;
constexpr uint32_t ADP_USB3_CS_2_ADBW_SHIFT = 12;
constexpr uint32_t ADP_USB3_CS_2_CMR = 1U << 31;
constexpr uint32_t ADP_USB3_CS_3 = 0x03;
constexpr uint32_t ADP_USB3_CS_3_SCALE_MASK = 0x3fU;
constexpr uint32_t ADP_USB3_CS_4 = 0x04;
constexpr uint32_t ADP_USB3_CS_4_MSLR_MASK = 0x7f000U;
constexpr uint32_t ADP_USB3_CS_4_MSLR_SHIFT = 12;
constexpr uint32_t ADP_USB3_CS_4_MSLR_20G = 0x1;

/* Hop register from TB_CFG_HOPS. 8 byte per entry. */
struct tb_regs_hop {
	/* DWORD 0 */
	uint32_t next_hop:11; /*
			  * hop to take after sending the packet through
			  * out_port (on the incoming port of the next switch)
			  */
	uint32_t out_port:6; /* next port of the path (on the same switch) */
	uint32_t initial_credits:7;
	uint32_t pmps:1;
	uint32_t unknown1:6; /* set to zero */
	bool enable:1;

	/* DWORD 1 */
	uint32_t weight:4;
	uint32_t unknown2:4; /* set to zero */
	uint32_t priority:3;
	bool drop_packages:1;
	uint32_t counter:11; /* index into TB_CFG_COUNTERS on this port */
	bool counter_enable:1;
	bool ingress_fc:1;
	bool egress_fc:1;
	bool ingress_shared_buffer:1;
	bool egress_shared_buffer:1;
	bool pending:1;
	uint32_t unknown3:3; /* set to zero */
} __attribute__((packed));

/* Plug Events registers */
constexpr unsigned TB_PLUG_EVENTS_PCIE_WR_DATA = 0x1b;
constexpr unsigned TB_PLUG_EVENTS_PCIE_CMD = 0x1c;
constexpr unsigned TB_PLUG_EVENTS_PCIE_CMD_BR_SHIFT = 10;
constexpr uint32_t TB_PLUG_EVENTS_PCIE_CMD_WRITE = 1U << 21;
constexpr uint32_t TB_PLUG_EVENTS_PCIE_CMD_COMMAND = 2U << 22;
constexpr uint32_t TB_PLUG_EVENTS_PCIE_CMD_REQ_ACK = 1U << 30;
constexpr uint32_t TB_PLUG_EVENTS_PCIE_CMD_TIMEOUT = 1U << 31;
constexpr uint32_t TB_PLUG_EVENTS_USB_DISABLE = 1U << 2;

/* Common link controller registers */
constexpr uint32_t TB_LC_DESC = 0x02;
constexpr uint32_t TB_LC_DESC_NLC_MASK = 0xfU;
constexpr uint32_t TB_LC_DESC_SIZE_SHIFT = 8;
constexpr uint32_t TB_LC_DESC_SIZE_MASK = 0xff00U;
constexpr uint32_t TB_LC_DESC_PORT_SIZE_SHIFT = 16;
constexpr uint32_t TB_LC_DESC_PORT_SIZE_MASK = 0xfff0000U;
constexpr uint32_t TB_LC_FUSE = 0x03;
constexpr uint32_t TB_LC_PORT_ATTR = 0x8d;
constexpr uint32_t TB_LC_PORT_ATTR_BE = 1U << 12;
constexpr uint32_t TB_LC_SX_CTRL = 0x96;
constexpr uint32_t TB_LC_SX_CTRL_L1C = 1U << 16;
constexpr uint32_t TB_LC_SX_CTRL_L2C = 1U << 20;
constexpr uint32_t TB_LC_SX_CTRL_UPSTREAM = 1U << 30;
constexpr uint32_t TB_TIME_VSEC_3_CS_26 = 0x1a;
constexpr uint32_t TB_TIME_VSEC_3_CS_26_TD = 1U << 22;
constexpr uint32_t TB_TIME_VSEC_3_CS_9 = 0x09;
constexpr uint32_t TB_TIME_VSEC_3_CS_9_TMU_OBJ_MASK = 3U << 16;
constexpr uint32_t TMU_ADP_CS_6_DISABLE_TMU_OBJ_CL1 = 1U << 2;
constexpr uint32_t TMU_ADP_CS_6_DISABLE_TMU_OBJ_CL2 = 1U << 3;
constexpr uint32_t TB_LC_SNK_ALLOCATION = 0x10;
constexpr uint32_t TB_LC_SNK_ALLOCATION_SNK0_MASK = 0xfU;
constexpr uint32_t TB_LC_SNK_ALLOCATION_SNK0_CM = 0x1;
constexpr uint32_t TB_LC_SNK_ALLOCATION_SNK1_SHIFT = 4;
constexpr uint32_t TB_LC_SNK_ALLOCATION_SNK1_MASK = 0xf0U;
constexpr uint32_t TB_LC_SNK_ALLOCATION_SNK1_CM = 0x1;

static_assert(sizeof(tb_cap_basic) == 2, "tb_cap_basic layout");
static_assert(sizeof(tb_cap_extended_short) == 4, "tb_cap_extended_short layout");
static_assert(sizeof(tb_cap_extended_long) == 8, "tb_cap_extended_long layout");
static_assert(sizeof(tb_cap_any) == 8, "tb_cap_any layout");
static_assert(sizeof(tb_cap_link_controller) == 12, "tb_cap_link_controller layout");
static_assert(sizeof(tb_cap_phy) == 8, "tb_cap_phy layout");
static_assert(sizeof(tb_eeprom_ctl) == 4, "tb_eeprom_ctl layout");
static_assert(sizeof(tb_cap_plug_events) == 52, "tb_cap_plug_events layout");
static_assert(sizeof(tb_regs_switch_header) == 20, "tb_regs_switch_header layout");
static_assert(sizeof(tb_regs_port_header) == 32, "tb_regs_port_header layout");
static_assert(sizeof(tb_regs_hop) == 8, "tb_regs_hop layout");

} } // namespace bstb::wire
