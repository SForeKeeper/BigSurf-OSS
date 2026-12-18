"""#675, #626: build MultiPipe.c with Linux's Xe2_LPD display allocation and DP link-status code pasted in, and run it.

Every decision the harness checks is made by a function cut from the vendored drm-kmod tree and KMS glue that
BigSurfXe's disp profile compiles:
  - #675 DP link-status check, retrain, short-pulse handler, and link-training fallback:
    intel_dp_link_ok, intel_dp_needs_link_retrain, intel_dp_retrain_link, intel_dp_check_link_state,
    intel_dp_short_pulse, intel_dp_hpd_pulse (intel_dp.c); reduce_link_rate, reduce_lane_count,
    reduce_link_params_in_rate_lane_order, intel_dp_get_link_train_fallback_values (intel_dp_link_training.c);
    drm_dp_channel_eq_ok (drm_dp_helper.c); bsxe_kms_dp_sync_status, bsxe_kms_dp_check_link (bsxe_kms_fb.c).
  - #626 Xe2_LPD multi-pipe DBuf, plane DDB, watermarks, CDCLK, voltage, PMDemand, power wells, joiner, QGV, and MST:
    skl_watermark.c (adlp_allowed_dbufs, adlp_check_mbus_joined, adlp_compute_dbuf_slices, skl_crtc_allocate_ddb,
    skl_cursor_allocation, skl_compute_wm_params, skl_compute_plane_wm, skl_compute_wm_levels, tgl_compute_sagv_wm,
    skl_compute_transition_wm, skl_crtc_allocate_plane_ddb, skl_need_wm_copy_wa, skl_max_wm0_lines,
    skl_is_vblank_too_short, skl_wm_check_vblank, intel_dbuf_enabled_slices, intel_dbuf_pre_plane_update,
    intel_dbuf_post_plane_update, intel_can_enable_sagv);
    intel_cdclk.c (xe2lpd_cdclk_table, bxt_calc_cdclk, calc_voltage_level, rplu_calc_voltage_level,
    intel_pixel_rate_to_cdclk, intel_crtc_compute_min_cdclk);
    intel_ddi.c (intel_ddi_compute_min_voltage_level); intel_audio.c (intel_audio_min_cdclk);
    intel_vdsc.c (intel_vdsc_min_cdclk); intel_bw.c (tgl_max_bw_index, mtl_find_qgv_points);
    intel_pmdemand.c (intel_pmdemand_update_max_ddiclk, intel_pmdemand_update_active_non_tc_phys,
    intel_pmdemand_atomic_check, intel_pmdemand_update_params);
    intel_display_power_map.c (xelpdp_pwdoms_pw_2, xelpdp_power_wells_main, xe2lpd_pwdoms_pica_tc);
    intel_display.c (intel_atomic_check_joiner); intel_dp.c (intel_dp_compute_link_config_wide);
    intel_dp_mst.c (intel_dp_mst_calc_pbn).

Run: python3 -I kexts/BigSurfXe/tests/kms/multipipe/predict_multipipe.py
"""
import importlib.util
import os
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('predict_panel', HERE.parent / 'panel/predict_panel.py')
pp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pp)
KEXT, DRM, INC, DISP = pp.KEXT, pp.DRM, pp.INC, pp.DISP


def cut_dp():
    dp = pp.forked(DISP / 'intel_dp.c')
    lt = pp.forked(DISP / 'intel_dp_link_training.c')
    helper = pp.src(DRM / 'display/drm_dp_helper.c')
    fb = pp.src(KEXT / 'glue/xe/bsxe_kms_fb.c')
    return '\n'.join([
        pp.fn(helper, 'dp_link_status'),
        pp.fn(helper, 'dp_get_lane_status'),
        pp.fn(helper, 'drm_dp_channel_eq_ok'),
        pp.fn(helper, 'drm_dp_128b132b_lane_channel_eq_done'),
        pp.fn(helper, 'drm_dp_max_dprx_data_rate'),
        pp.fn(dp, 'intel_dp_is_edp'),
        pp.fn(dp, 'intel_dp_common_rate'),
        pp.fn(dp, 'intel_dp_max_common_rate'),
        pp.fn(dp, 'intel_dp_rate_index'),
        pp.fn(dp, 'intel_dp_link_required'),
        pp.fn(dp, 'intel_dp_effective_data_rate'),
        pp.fn(dp, 'intel_dp_max_link_data_rate'),
        pp.fn(dp, 'intel_dp_mode_clock'),
        pp.fn(dp, 'intel_dp_compute_link_config_wide'),
        pp.fn(dp, 'intel_dp_link_ok'),
        pp.fn(dp, 'intel_dp_needs_link_retrain'),
        pp.fn(dp, 'intel_dp_has_connector'),
        pp.fn(dp, 'wait_for_connector_hw_done'),
        pp.fn(dp, 'intel_dp_get_active_pipes'),
        pp.fn(dp, 'intel_dp_is_connected'),
        pp.fn(dp, 'intel_dp_retrain_link'),
        pp.fn(dp, 'intel_dp_check_link_state'),
        pp.fn(dp, 'intel_dp_short_pulse'),
        pp.fn(dp, 'intel_dp_hpd_pulse'),
        pp.between(lt, 'static bool intel_dp_can_link_train_fallback_for_edp(',
                   'static bool intel_dp_schedule_fallback_link_training('),
        pp.between(fb, 'int bsxe_kms_dp_sync_status(', 'int bsxe_kms_crtc_pipe('),
    ])


def cut_wm_dbuf():
    wm = pp.forked(DISP / 'skl_watermark.c')
    return '\n'.join([
        pp.fn(wm, 'skl_needs_memory_bw_wa'),
        pp.fn(wm, 'intel_has_sagv'),
        pp.fn(wm, 'skl_crtc_can_enable_sagv'),
        pp.fn(wm, 'tgl_crtc_can_enable_sagv'),
        pp.fn(wm, 'intel_crtc_can_enable_sagv'),
        pp.fn(wm, 'intel_can_enable_sagv'),
        pp.fn(wm, 'skl_ddb_entry_init'),
        pp.fn(wm, 'intel_dbuf_slice_size'),
        pp.fn(wm, 'skl_ddb_entry_for_slices'),
        pp.fn(wm, 'mbus_ddb_offset'),
        pp.fn(wm, 'skl_ddb_dbuf_slice_mask'),
        pp.fn(wm, 'intel_crtc_ddb_weight'),
        pp.fn(wm, 'intel_crtc_dbuf_weights'),
        pp.fn(wm, 'skl_crtc_allocate_ddb'),
        pp.fn(wm, 'skl_wm_latency'),
        pp.fn(wm, 'skl_cursor_allocation'),
        pp.between(wm, 'struct dbuf_slice_conf_entry {', 'static u8 dg2_compute_dbuf_slices('),
        pp.fn(wm, 'use_minimal_wm0_only'),
        pp.fn(wm, 'skl_total_relative_data_rate'),
        pp.fn(wm, 'skl_check_wm_level'),
        pp.fn(wm, 'skl_check_nv12_wm_level'),
        pp.between(wm, 'static bool skl_need_wm_copy_wa(', '/*\n * The max latency should be 257'),
        pp.between(wm, 'static uint_fixed_16_16_t\nskl_wm_method1(', 'static int skl_build_plane_wm_single('),
        pp.between(wm, 'static bool\nskl_is_vblank_too_short(', 'static int skl_build_pipe_wm('),
        pp.fn(wm, 'intel_dbuf_enabled_slices'),
        pp.fn(wm, 'intel_dbuf_pre_plane_update'),
        pp.fn(wm, 'intel_dbuf_post_plane_update'),
    ])


def cut_cdclk_bw_pmdemand():
    cdclk = pp.forked(DISP / 'intel_cdclk.c')
    ddi = pp.forked(DISP / 'intel_ddi.c')
    audio = pp.forked(DISP / 'intel_audio.c')
    vdsc = pp.forked(DISP / 'intel_vdsc.c')
    bw = pp.forked(DISP / 'intel_bw.c')
    pmd = pp.forked(DISP / 'intel_pmdemand.c')
    disp = pp.forked(DISP / 'intel_display.c')
    mst = pp.forked(DISP / 'intel_dp_mst.c')
    mst_topo = pp.src(DRM / 'display/drm_dp_mst_topology.c')
    pw = pp.forked(DISP / 'intel_display_power_map.c')
    return '\n'.join([
        pp.array(cdclk, 'xe2lpd_cdclk_table'),
        pp.fn(cdclk, 'intel_cdclk_ppc'),
        pp.fn(cdclk, 'intel_cdclk_guardband'),
        pp.fn(cdclk, 'bxt_calc_cdclk'),
        pp.fn(cdclk, 'calc_voltage_level'),
        pp.fn(cdclk, 'rplu_calc_voltage_level'),
        pp.fn(cdclk, 'intel_pixel_rate_to_cdclk'),
        pp.fn(cdclk, 'intel_planes_min_cdclk'),
        pp.fn(ddi, 'tgl_ddi_min_voltage_level'),
        pp.fn(ddi, 'jsl_ddi_min_voltage_level'),
        pp.fn(ddi, 'icl_ddi_min_voltage_level'),
        pp.fn(ddi, 'intel_ddi_compute_min_voltage_level'),
        pp.fn(audio, 'intel_audio_min_cdclk'),
        pp.fn(vdsc, 'intel_dsc_get_vdsc_per_pipe'),
        pp.fn(vdsc, 'intel_dsc_get_num_vdsc_instances'),
        pp.fn(vdsc, 'intel_vdsc_min_cdclk'),
        pp.fn(cdclk, 'intel_crtc_compute_min_cdclk'),
        pp.fn(bw, 'tgl_max_bw_index'),
        pp.fn(bw, 'mtl_find_qgv_points'),
        pp.between(pmd, 'void\nintel_pmdemand_update_phys_mask(',
                   'static bool intel_pmdemand_check_prev_transaction('),
        pp.fn(pmd, 'intel_pmdemand_update_params'),
        pp.fn(disp, 'joiner_primary_pipe'),
        pp.fn(disp, 'intel_crtc_joined_pipe_mask'),
        pp.fn(disp, 'intel_crtc_num_joined_pipes'),
        pp.fn(disp, 'intel_crtc_is_joiner_secondary'),
        pp.fn(disp, 'intel_crtc_is_joiner_primary'),
        pp.fn(disp, 'intel_atomic_check_joiner'),
        pp.fn(mst_topo, 'drm_dp_get_vc_payload_bw'),
        pp.fn(mst, 'intel_dp_mst_calc_pbn'),
        pp.between(pw, '#define XELPDP_PW_2_POWER_DOMAINS', 'I915_DECL_PW_DOMAINS(xelpdp_pwdoms_aux_tc1,'),
    ])


def build(out_dir):
    text = (HERE / 'MultiPipe.c').read_text()
    replacements = (
        ('// ACTUAL_DP_CODE', cut_dp()),
        ('// ACTUAL_WM_DBUF_CODE', cut_wm_dbuf()),
        ('// ACTUAL_CDCLK_BW_PMDEMAND_CODE', cut_cdclk_bw_pmdemand()),
    )
    for marker, body in replacements:
        assert marker in text, marker
        text = text.replace(marker, body)
    fixture = Path(out_dir) / 'MultiPipe.c'
    fixture.write_text(text)
    exe = Path(out_dir) / 'multipipe'
    r = subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-Wall', '-Werror', '-Wno-unused-function', '-Wno-unused-variable', '-ferror-limit=40',
                        str(fixture), '-o', str(exe)], capture_output=True, text=True)
    return exe, r


def main():
    with tempfile.TemporaryDirectory() as d:
        exe, r = build(d)
        if r.returncode:
            sys.stderr.write(r.stderr[-8000:])
            return r.returncode
        r = subprocess.run([str(exe)], capture_output=True, text=True,
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        sys.stdout.write(r.stdout)
        if r.returncode:
            sys.stderr.write(r.stderr[-8000:])
        return r.returncode


if __name__ == '__main__':
    sys.exit(main())
