// SPDX-License-Identifier: BSD-3-Clause
// Independently expressed c107 wire layouts. Protocol reference: Intel iwlwifi,
// Linux c03c1a14507dfaf8b856c2608f9ac216021fc222 fw/api/*.h (BSD alternative).
#pragma once
#include "Protocol.hpp"
namespace bigsurf { namespace wire {
#pragma pack(push,1)
struct SessionProtection {uint32_t link,action,configuration,durationTu,repetitions,interval;};
struct PhyConfiguration {uint32_t configuration,flowTrigger,eventTrigger,filters[4];};
struct PhyContext {uint32_t id,action,channel;uint8_t band,width,control,reserved;
    uint32_t lmac;uint8_t sbbWidth,sbbControl;uint16_t puncture;uint32_t dsp;uint8_t secondary,reserved2[3];};
struct Qos {uint16_t cwMin,cwMax;uint8_t aifs,fifo;uint16_t txop;};
struct MacConfiguration {uint32_t id,action,type;uint8_t address[6];uint16_t reserved;
    uint32_t filters;uint8_t he,heAp,eht,uhr;uint32_t reserved2,nicNotAck;
    uint8_t associated,esrTimeout;uint16_t mediumSync,associationId,reserved3,policy,reserved4;
    uint32_t ctwin,reserved5;};
struct LinkConfiguration {uint32_t action,id,mac,phy;uint8_t address[6];uint16_t reserved;
    uint32_t modifications,active;uint8_t blockTx,modifyBandwidth,reserved2[2];
    uint32_t cckRates,ofdmRates,shortPreamble,shortSlot,protection,qosFlags;Qos qos[5];
    uint8_t packetExtension,ecwMin,ecwMax,feedback;uint16_t heBackoff[4][4];
    uint32_t beaconInterval,dtimInterval;uint16_t puncture,rtsThreshold;uint32_t flags,flagMask;
    uint8_t referenceBssid[6];uint16_t reserved3;uint8_t bssidIndex,bssColor,specLink,disableUl;
    uint8_t ibssBssid[6];uint16_t reserved4;uint8_t npca[8];Qos priority;uint32_t reserved5[4];};
struct StationConfiguration {uint32_t id,linkMask;uint8_t mldAddress[6];uint16_t reserved;
    uint8_t linkAddress[6];uint16_t reserved2;uint32_t type,associationId,beamform,mfp,mimo,mimoProtection,
    ackEnabled,randomAllocation,ampduSpacing,ampduSize,spLength,uapsd;
    uint8_t packetExtension[2][5][2];uint32_t htc;uint8_t ldpc,icf,dpsPad,dpsDelay,dps,micPad,micDelay,nmi;
    uint8_t ndiAddress[6],reserved3[2];};
struct SecurityKey {uint32_t action,stationMask,id,flags;uint8_t material[32],micRx[8],micTx[8];uint64_t rxPn,txPn;};
struct QueueConfiguration {uint32_t operation,stationMask;uint8_t tid,reserved[3];uint32_t flags,sizeCode;uint64_t byteCounts,tfds;};
struct DevicePower {uint16_t flags,reserved;};
struct MacPower {uint32_t id;uint16_t flags,keepAliveSeconds;uint32_t rxDataTimeout,txDataTimeout;
    uint8_t lprxRssiThreshold,skipDtimPeriods,qndpTid,uapsdAcFlags;};
struct DebugConfiguration {uint32_t type,configuration;};
struct RateConfiguration {uint32_t stationMask,phy;uint8_t width,mode,chains,sgi;
    uint16_t flags,legacyRates;uint32_t htRates[2][3];uint16_t maxMpdu,maxTxop;};
struct ScanChannel {uint32_t flags;uint8_t number,psd,iterations,interval;};
struct ScanGeneral {uint16_t flags;uint8_t reserved,link,activeDwell[2],default2G,default5G,social,flags2;
    uint16_t budget;uint32_t maxOut[2],suspend[2],priority;uint8_t passiveDwell[2],fragments[2];};
struct ProbeSegment {uint16_t offset,length;};
struct Ssid {uint8_t id,length,data[32];};
struct ScanRequest {uint32_t uid,priority;ScanGeneral general;uint8_t channelFlags,count,aps[2];
    ScanChannel channels[68];uint16_t scheduleInterval[1];uint8_t scheduleIterations,scheduleReserved;
    uint16_t schedule2Interval;uint8_t schedule2Iterations,schedule2Reserved;uint16_t delay,reserved;
    ProbeSegment header,bands[3],common;uint8_t probe[512],shortCount,bssidCount;uint16_t probeReserved;
    Ssid ssids[20];uint32_t shortSsids[8];uint8_t bssids[16][6];};
#pragma pack(pop)
static_assert(sizeof(SessionProtection)==24,"SESSION_PROTECTION v2");
static_assert(sizeof(PhyConfiguration)==28,"PHY_CONFIG v3");
static_assert(sizeof(PhyContext)==32,"PHY_CONTEXT v6");
static_assert(sizeof(MacConfiguration)==56,"MAC_CONFIG v4");
static_assert(sizeof(LinkConfiguration)==208,"LINK_CONFIG v8");
static_assert(sizeof(StationConfiguration)==112,"STA_CONFIG v3");
static_assert(sizeof(SecurityKey)==80,"SEC_KEY v1");
static_assert(sizeof(QueueConfiguration)==36,"SCD_QUEUE_CONFIG v3");
static_assert(sizeof(DevicePower)==4,"PM_POWER_TABLE_CMD v7");
static_assert(sizeof(MacPower)==20,"MAC_PM_POWER_TABLE v3");
static_assert(sizeof(DebugConfiguration)==8,"LDBG_CONFIG token");
static_assert(sizeof(RateConfiguration)==44,"TLC_CONFIG v6");
static_assert(sizeof(ScanGeneral)==36,"SCAN_GENERAL v11");
static_assert(sizeof(ScanRequest)==1948,"SCAN_REQUEST v18");

// fw/api/mac-cfg.h:iwl_link_ctx_modify_flags. This station path requests
// HE parameters only for an associated HE link, never EHT or bandwidth.
constexpr uint32_t LinkModifyActive=1U<<0,LinkModifyRates=1U<<1,
    LinkModifyProtection=1U<<2,LinkModifyQos=1U<<3,LinkModifyBeacon=1U<<4,LinkModifyHe=1U<<5,
    LinkModifyBssColor=1U<<6,LinkModifyEht=1U<<7,LinkModifyAll=0xff;
// Masks Linux uses at each step. Open: mac80211 do_open resets ERP
// (ERP_PREAMBLE|ERP_SLOT|ERP_CTS_PROT -> RATES_INFO|PROTECT_FLAGS,
// mac80211.c:1301-1336). Associated: link.c:702-708 ALL & ~(ACTIVE|EHT), with
// HE_PARAMS stripped for a non-HE link in iwl_mld_change_link_in_fw (0x5e).
constexpr uint32_t LinkMaskOpen=LinkModifyRates|LinkModifyProtection,
    LinkMaskAssociated=LinkModifyAll&~(LinkModifyActive|LinkModifyEht|LinkModifyHe);
// An HE association keeps HE_PARAMS in the associated mask (0x7e).
constexpr uint32_t LinkMaskAssociatedHe=LinkMaskAssociated|LinkModifyHe;
enum class LinkPhase {Add,Open,Bind,Activate,Associated,Deactivate,Remove};

// Linux mld/link.c:iwl_mld_add_link_to_fw creates an inactive, unbound link.
// Rates/QoS/beacon/HE fields belong to later MODIFY commands, not ADD.
inline LinkConfiguration addLink(const uint8_t (&address)[6],uint8_t fw,uint8_t mac,uint8_t spec) {
    LinkConfiguration cmd={};cmd.action=1;cmd.phy=0xff;cmd.id=fw;cmd.mac=mac;cmd.specLink=spec;
    for(unsigned i=0;i<6;++i)cmd.address[i]=address[i];
    return cmd;
}

// mld/link.c:478-493 iwl_mld_rm_link_from_fw: firmware and IEEE link IDs, phy
// FW_CTXT_ID_INVALID, action FW_CTXT_ACTION_REMOVE; every other field zero.
inline LinkConfiguration removeLink(uint8_t fw,uint8_t spec) {
    LinkConfiguration cmd={};cmd.action=3;cmd.phy=0xff;cmd.id=fw;cmd.specLink=spec;
    return cmd;
}
// fw/api/mac-cfg.h iwl_remove_sta_cmd (STA_REMOVE_CMD, mld/sta.c:657-671).
struct StationRemove {uint32_t id;};
static_assert(sizeof(StationRemove)==4,"STA_REMOVE_CMD");

// Linux mld/link.c:iwl_mld_change_link_in_fw builds the whole snapshot for
// every MODIFY, whatever the mask: ids, phy (0xff without a channel context),
// local address, active, rates (only with a channel context), preamble/slot,
// protection, QoS and beacon timing; HE/EHT/UHR fields stay zero for a
// non-HE link (goto send_cmd) and flags is 0. QoS: per-AC mac80211 queue
// params placed at fw AC index (BK,BE,VI,VO = 0..3, fw/api/mac.h) with
// fifos_mask BIT(IWL_BZ_EDCA_TX_FIFO_<ac>) = 1,2,4,8 (mld.h:588-601) and
// edca_txop = txop*32 (link.c:215-241). Until association (and for a BSS
// without WMM) mac80211 keeps ieee80211_set_wmm_default(.., enable_qos=false):
// every AC cw_min 15 (aCWmin, OFDM-capable), cw_max 1023, aifs 2, txop 0 and
// link->qos false (no UPDATE_EDCA). qos_flags carries MAC_QOS_FLG_TGN once
// the chandef is HT (not 20_NOHT, link.c:243-244), already while binding.
struct LinkSnapshot {uint32_t mask=0,phy=0;bool active=false;uint32_t cck=0,ofdm=0;bool shortPreamble=false,shortSlot=false;
    uint32_t protection=0,beaconInterval=0,dtimInterval=0,qosFlags=0;
    Qos qos[4]={{15,1023,2,1,0},{15,1023,2,2,0},{15,1023,2,4,0},{15,1023,2,8,0}};
    // #670 HE parameters (link.c:325-388), sent with LINK_CONTEXT_MODIFY_HE_PARAMS
    // once associated to an HE AP: htc_trig_based_pkt_ext, rand_alloc_ecwmin/max,
    // trig_based_txf {cwmin, cwmax, aifsn, mu_time} per fw AC, bss_color,
    // frame_time_rts_th, ul_mu_data_disable and LINK_FLG_* flags.
    uint8_t packetExtension=0,ecwMin=0,ecwMax=0,bssColor=0,ulMuDisable=0;uint16_t rtsThreshold=0;
    uint16_t heBackoff[4][4]={};uint32_t flags=0;};
inline LinkConfiguration modifyLink(const uint8_t (&address)[6],const LinkSnapshot &s,uint8_t fw,uint8_t mac,uint8_t spec) {
    LinkConfiguration cmd={};cmd.action=2;cmd.id=fw;cmd.mac=mac;cmd.specLink=spec;cmd.phy=s.phy;
    for(unsigned i=0;i<6;++i)cmd.address[i]=address[i];
    cmd.modifications=s.mask;cmd.active=s.active;cmd.cckRates=s.cck;cmd.ofdmRates=s.ofdm;
    cmd.shortPreamble=s.shortPreamble;cmd.shortSlot=s.shortSlot;cmd.protection=s.protection;cmd.qosFlags=s.qosFlags;
    for(unsigned ac=0;ac<4;++ac)cmd.qos[ac]=s.qos[ac];
    cmd.beaconInterval=s.beaconInterval;cmd.dtimInterval=s.dtimInterval;
    cmd.packetExtension=s.packetExtension;cmd.ecwMin=s.ecwMin;cmd.ecwMax=s.ecwMax;
    for(unsigned ac=0;ac<4;++ac)for(unsigned i=0;i<4;++i)cmd.heBackoff[ac][i]=s.heBackoff[ac][i];
    cmd.bssColor=s.bssColor;cmd.rtsThreshold=s.rtsThreshold;cmd.disableUl=s.ulMuDisable;cmd.flags=s.flags;
    return cmd;
}

// fw/api/phy-ctxt.h:11-13,16-18 and :37-39 (IWL_PHY_CTRL_POS_*).
constexpr uint8_t PhyBand5=0,PhyBand24=1,PhyWidth20=0,PhyControlAbove=4;
// mld/phy.c:136-176 iwl_mld_phy_fw_action for a chandef without an AP (SBB)
// chandef or NPCA: ci.channel is the control channel (chan->hw_value), width
// IWL_PHY_CHANNEL_MODE20/40/80, ctrl_pos relative to center_freq1 (0 at 20
// MHz), SBB fields, puncture, lmac and DSP flags zero, and the secondary
// control channel placed on the other side, ctrl_pos ^ IWL_PHY_CTRL_POS_ABOVE.
// #671: IWL_PHY_CHANNEL_MODE320 (4) and puncture_mask (chandef->punctured,
// PHY_CONTEXT v6), where mld sends puncturing instead of LINK EHT params.
inline PhyContext phyContext(uint32_t action,unsigned channel,uint8_t width=PhyWidth20,uint8_t controlPosition=0,uint16_t puncture=0) {
    PhyContext cmd={};cmd.id=0;cmd.action=action;cmd.channel=channel;
    cmd.band=channel<=14?PhyBand24:PhyBand5;cmd.width=width;cmd.control=controlPosition;cmd.puncture=puncture;
    cmd.secondary=static_cast<uint8_t>(cmd.control^PhyControlAbove);
    return cmd;
}
// #673 PHY_BAND_6 (phy-ctxt.h:13): the band is given, since 6 GHz channel
// numbers overlap the 2.4/5 GHz ones (iwl_mld_nl80211_band_to_fw).
constexpr uint8_t PhyBand6=2;
// #673 fw/api/power.h:855-861 iwl_txpower_constraints_cmd
// (AP_TX_POWER_CONSTRAINTS_CMD, PHY_OPS_GROUP 0x0c, version 1).
struct TxPowerConstraints {uint16_t link,apType;int8_t eirp[5],psd[16];uint8_t reserved[3];};
static_assert(sizeof(TxPowerConstraints)==28,"iwl_txpower_constraints_cmd");
inline PhyContext phyContext(uint32_t action,unsigned channel,uint8_t band,uint8_t width,uint8_t controlPosition,uint16_t puncture) {
    auto cmd=phyContext(action,channel,width,controlPosition,puncture);cmd.band=band;return cmd;
}

// fw/api/mac-cfg.h:337-341 (MLD MAC_CFG_FILTER_*). Linux mld/iface.c:
// iwl_mld_fill_mac_cmd_sta (252-271) sets ACCEPT_GRP always and ACCEPT_BEACON
// only while not associated (or on ADD). CONTROL_AND_MGMT is P2P-device/
// listener only (iface.c:367,394) and BCAST_PROBE_RESP is never set for a STA.
constexpr uint32_t MacFilterGroup=1U<<2,MacFilterBeacon=1U<<3;
inline uint32_t stationMacFilters(bool associated) {return MacFilterGroup|(associated?0:MacFilterBeacon);}

// fw/api/power.h:iwl_mac_power_cmd (CLIENT_PM_POWER_TABLE_S_VER_3). Linux
// mld/mac80211.c:iwl_mld_mac80211_add_interface sends it for a non-MLD station
// right after MAC ADD and LINK ADD, before any link is activated (mvm does
// the same and notes firmware complains otherwise). mld/power.c:
// iwl_mld_power_build_cmd before association: no beacon/DTIM yet, so keep
// alive is the 25 s floor; PS disabled (vif->cfg.ps false); 100 ms legacy
// RX/TX data timeouts; no LPRX, DTIM skip or uAPSD. POWER_SAVE_ENA is omitted
// to match the device power command already sent with CAM flags (Linux
// power_scheme=CAM sends 0 in both).
// fw/api/debug.h:534-554 and fw/dbg.c:2459-2481 (iwl_fw_disable_dbg_asserts):
// DEBUG_TOKEN_CONFIG_TYPE (0x2B) with IWL_FW_DBG_CONFIG_TOKEN (0x00010001)
// disables firmware debug asserts. mld/fw.c:452 sends it first in
// iwl_mld_config_fw on BZ whenever no yoyo debug preset is loaded (default).
inline DebugConfiguration disableDebugAsserts() {return {0x2B,0x00010001};}
// fw/api/power.h:iwl_device_power_flags (DEVICE_POWER_CMD 0x77) and
// iwl_power_flags (MAC_PM_POWER_TABLE 0xa9); mld/constants.h short PS
// timeouts (2 TU TX, 40 TU RX, in microseconds).
constexpr uint16_t DevicePowerSaveEnable=1U<<0,DevicePowerNoSleepTillD3=1U<<7;
constexpr uint16_t MacPowerSaveEnable=1U<<0,MacPowerManagementEnable=1U<<1,MacPowerSkipOverDtim=1U<<2;
constexpr uint32_t MacPowerShortTxTimeoutUs=2*1024,MacPowerShortRxTimeoutUs=40*1024;
inline DevicePower devicePower() {return {};}
inline MacPower stationMacPower(uint32_t mac) {
    MacPower cmd={};cmd.id=mac;cmd.keepAliveSeconds=25;cmd.rxDataTimeout=cmd.txDataTimeout=100000;
    return cmd;
}
// Controller "FirmwarePowerSave" string derived from transport/sleep state and
// the acknowledged DEVICE_POWER_CMD (iwl_mld_update_device_power, mld/power.c)
// and MAC_PM_POWER_TABLE v3 (iwl_mld_power_build_cmd, mld/power.c) (#908).
// Departures from Linux mld/power.c: BigSurfWiFi keeps IWL_POWER_SCHEME_CAM
// (flags 0 in both commands, vif->cfg.ps false, so no BSS_CHANGED_PS or
// BSS_CHANGED_BEACON_INFO resend) for AC/interactive latency, and stops the
// firmware and DMA on disable and system sleep instead of entering WoWLAN D3.
inline const char *firmwarePowerSave(bool configured,bool sleeping,bool quarantined,
                                     uint16_t deviceFlags,const MacPower &mac) {
    if(quarantined)return "unknown-quarantined";
    if(!configured)return sleeping?"suspended":"stopped";
    if((deviceFlags&DevicePowerNoSleepTillD3) || (mac.flags&MacPowerSkipOverDtim))return "d3";
    if(!(deviceFlags&DevicePowerSaveEnable) || !(mac.flags&MacPowerSaveEnable) ||
       !(mac.flags&MacPowerManagementEnable))return "off";
    if(mac.txDataTimeout==MacPowerShortTxTimeoutUs && mac.rxDataTimeout==MacPowerShortRxTimeoutUs)
        return "low-latency";
    return "on";
}

struct Nvm {
    uint32_t sku=0,txChains=0,rxChains=0;bool lar=false;unsigned count=0;
    uint32_t channels[115]={};
    bool parse(Bytes data) {
        if(!data.data || data.size<28)return false;
        const unsigned n=u32(data.data+24);if(!n || n>115 || data.size<28+size_t(n)*4)return false;
        sku=u32(data.data+8);txChains=u32(data.data+12);rxChains=u32(data.data+16);lar=u32(data.data+20)!=0;
        if(!(txChains&3) || !(rxChains&3) || (txChains&~3U) || (rxChains&~3U))return false;
        count=n;for(unsigned i=0;i<n;++i)channels[i]=u32(data.data+28+i*4);return true;
    }
};
} }
