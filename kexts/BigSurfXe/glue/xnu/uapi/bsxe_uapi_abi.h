/* SPDX-License-Identifier: MIT */
/*
 * D2 (#98) kernel-vs-userland uAPI ABI table.
 *
 * Names only. BSXE_UAPI_ABI_TABLE(S, O, C) lists every struct of Linux 6.14 xe_drm.h, the drm.h subset the
 * transport admits and nmx_drm_uapi.h (S: sizeof), the members whose offsets userland and the filter rely on
 * (O: offsetof) and every command word the filter names (C, from BSXE_UAPI_CMD_LIST). Two units expand it in the same
 * order:
 *   - glue/xnu/uapi/bsxe_uapi_lkpi.c, with the kernel include set (bsdcompat + drm-kmod uapi, -mkernel), into
 *     bsxe_uapi_abi_values[] (entry 0 is the count) in the d2 kext;
 *   - tests/uapi/abi_user.c, against the macOS SDK and userspace/BigSurfXe/include (what libdrm, ANV and bsxe-xe
 *     are built with), printing names and values.
 * tools/audit-xe.py T-UAPI-ABI reads the first from the d2 object and runs the second; the two tables must be equal.
 * The keys are those of userspace/BigSurfXe/tests/abi_probe.c (struct, struct.member, macro name), so T1's probe is
 * checked against the same values.
 */
#ifndef BSXE_UAPI_ABI_H
#define BSXE_UAPI_ABI_H

#include "../../include/bsxe_uapi_cmds.h"

#define BSXE_UAPI_ABI_STRUCTS(S)                                                                        \
    S(drm_version) S(drm_gem_close) S(drm_get_cap) S(drm_set_client_cap) S(drm_prime_handle)              \
    S(drm_pciinfo) S(drm_syncobj_create) S(drm_syncobj_destroy) S(drm_syncobj_handle)                     \
    S(drm_syncobj_transfer) S(drm_syncobj_wait) S(drm_syncobj_timeline_wait) S(drm_syncobj_eventfd)       \
    S(drm_syncobj_array) S(drm_syncobj_timeline_array)                                                    \
    S(drm_xe_user_extension) S(drm_xe_ext_set_property) S(drm_xe_engine_class_instance) S(drm_xe_engine)  \
    S(drm_xe_query_engines) S(drm_xe_mem_region) S(drm_xe_query_mem_regions) S(drm_xe_query_config)       \
    S(drm_xe_gt) S(drm_xe_query_gt_list) S(drm_xe_query_topology_mask) S(drm_xe_query_engine_cycles)      \
    S(drm_xe_query_uc_fw_version) S(drm_xe_device_query) S(drm_xe_gem_create) S(drm_xe_gem_mmap_offset)   \
    S(drm_xe_vm_create) S(drm_xe_vm_destroy) S(drm_xe_vm_bind_op) S(drm_xe_vm_bind)                       \
    S(drm_xe_exec_queue_create) S(drm_xe_exec_queue_destroy) S(drm_xe_exec_queue_get_property)            \
    S(drm_xe_sync) S(drm_xe_exec) S(drm_xe_wait_user_fence) S(drm_xe_observation_param) S(drm_xe_oa_unit) \
    S(drm_xe_query_oa_units) S(drm_xe_oa_config) S(drm_xe_oa_stream_status) S(drm_xe_oa_stream_info)      \
    S(nmx_drm_mmap) S(nmx_drm_munmap) S(nmx_drm_sysfs_get)

#define BSXE_UAPI_ABI_OFFSETS(O)                                                                          \
    O(drm_version, name) O(drm_pciinfo, vendor_id) O(drm_syncobj_wait, timeout_nsec)                      \
    O(drm_syncobj_wait, deadline_nsec) O(drm_syncobj_timeline_wait, timeout_nsec)                         \
    O(drm_xe_device_query, data) O(drm_xe_gem_create, handle) O(drm_xe_gem_create, cpu_caching)           \
    O(drm_xe_gem_mmap_offset, flags) O(drm_xe_gem_mmap_offset, offset) O(drm_xe_vm_create, vm_id)         \
    O(drm_xe_vm_bind_op, obj_offset) O(drm_xe_vm_bind_op, userptr) O(drm_xe_vm_bind_op, range)            \
    O(drm_xe_vm_bind_op, addr) O(drm_xe_vm_bind_op, op) O(drm_xe_vm_bind_op, flags)                       \
    O(drm_xe_vm_bind_op, pat_index) O(drm_xe_vm_bind, bind) O(drm_xe_vm_bind, num_syncs)                  \
    O(drm_xe_vm_bind, syncs) O(drm_xe_exec_queue_create, instances) O(drm_xe_exec_queue_create, exec_queue_id) \
    O(drm_xe_sync, handle) O(drm_xe_sync, addr) O(drm_xe_sync, timeline_value) O(drm_xe_exec, num_syncs) \
    O(drm_xe_exec, syncs) O(drm_xe_exec, address) O(drm_xe_wait_user_fence, op)                           \
    O(drm_xe_wait_user_fence, flags) O(drm_xe_wait_user_fence, value) O(drm_xe_wait_user_fence, timeout)  \
    O(drm_xe_wait_user_fence, exec_queue_id) O(nmx_drm_mmap, prot) O(nmx_drm_mmap, addr)                  \
    O(nmx_drm_sysfs_get, value)

/* S(struct), O(struct, member), C(field, command macro) */
#define BSXE_UAPI_ABI_TABLE(S, O, C) BSXE_UAPI_ABI_STRUCTS(S) BSXE_UAPI_ABI_OFFSETS(O) BSXE_UAPI_CMD_LIST(C)

/* Entries in the table (the kernel array holds this many values after its count). */
#define BSXE_UAPI_ABI_ONE_S(t) +1
#define BSXE_UAPI_ABI_ONE_O(t, m) +1
#define BSXE_UAPI_ABI_ONE_C(name, def) +1
#define BSXE_UAPI_ABI_COUNT \
    (0 BSXE_UAPI_ABI_STRUCTS(BSXE_UAPI_ABI_ONE_S) BSXE_UAPI_ABI_OFFSETS(BSXE_UAPI_ABI_ONE_O) \
     BSXE_UAPI_CMD_LIST(BSXE_UAPI_ABI_ONE_C))

#endif
