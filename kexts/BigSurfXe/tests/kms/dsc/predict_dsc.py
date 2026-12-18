"""#126 X3: build DscPredict.c with Linux's own DP link, DSC and FEC code pasted in, and run it on an external sink.

PLAN-xdr.md section 2 and stage X3. Every decision the harness prints is made by a function cut from the vendored
drm-kmod tree the port compiles: the uncompressed-or-DSC choice, the joiner count, FEC, the slice count, pipe and
compressed bpp and the link (intel_dp.c), the rate-control parameters (intel_vdsc.c, intel_qp_tables.c,
drm_dsc_helper.c), the sink's DSC capability fields (drm_dp_helper.c), and the enable steps in their commit order:
the sink's decompression enable over AUX, FEC_READY, DP_TP_CTL FEC, the PPS SDP, the pipe's DSS_CTL and PPS
registers, the FEC status wait (intel_dp.c, intel_ddi.c, intel_vdsc.c). DscPredict.c holds the doubles: the
display (Xe2_LPD, display version 20), one SST DP connector on a Type-C port, the DPCD as an array and the
register file as a write log. The text helpers come from ../panel/predict_panel.py.

Run: python3 -I kexts/BigSurfXe/tests/kms/dsc/predict_dsc.py --dpcd-000 HEX --dpcd-060 HEX --dpcd-090 HEX
     --lttpr HEX --bpc N --mode CLOCK,HDISPLAY,HTOTAL,VDISPLAY,VTOTAL [--mode ...] [--force-dsc] [--pipe N]
     [--fail-aux 0x160] [--fec-not-detected] [--fec-not-live] [--fec-stale]
"""
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True   # the host run checks that no source changes while it runs
HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('predict_panel', HERE.parent / 'panel/predict_panel.py')
pp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pp)
src, fn, between, defines, struct, array, span, strip_includes = (pp.src, pp.fn, pp.between, pp.defines, pp.struct,
                                                                    pp.array, pp.span, pp.strip_includes)
KEXT, DRM, INC, DISP = pp.KEXT, pp.DRM, pp.INC, pp.DISP
I915_REG = KEXT / 'vendor/linux-6.14/drivers/gpu/drm/i915/i915_reg.h'


def headers():
    mode_h = src(INC / 'uapi/drm/drm_mode.h')
    modes_h = src(INC / 'drm/drm_modes.h')
    fixed_h = src(INC / 'drm/drm_fixed.h')
    helper_h = src(INC / 'drm/display/drm_dp_helper.h')
    return '\n'.join([
        between(mode_h, '#define DRM_DISPLAY_MODE_LEN', '#define  DRM_MODE_FLAG_ALL'),
        'enum hdmi_picture_aspect { HDMI_PICTURE_ASPECT_NONE, HDMI_PICTURE_ASPECT_4_3, HDMI_PICTURE_ASPECT_16_9,'
        ' HDMI_PICTURE_ASPECT_64_27, HDMI_PICTURE_ASPECT_256_135, HDMI_PICTURE_ASPECT_RESERVED };',
        defines(mode_h, ['DRM_MODE_CONNECTOR_DisplayPort', 'DRM_MODE_CONNECTOR_eDP']),
        between(modes_h, 'enum drm_mode_status {', 'struct drm_connector;\nstruct drm_cmdline_mode;'),
        strip_includes(src(INC / 'drm/display/drm_dp.h')),
        strip_includes(src(INC / 'drm/display/drm_dsc.h')),
        between(src(INC / 'drm/display/drm_dsc_helper.h'), 'enum drm_dsc_params_type {', '};', True),
        between(helper_h, 'enum drm_dp_quirk {', '};', True),
        between(src(DISP / 'intel_display_types.h'), 'enum drrs_type {', '};', True),
        fn(fixed_h, 'fxp_q4_from_int'), fn(fixed_h, 'fxp_q4_to_int'), fn(fixed_h, 'fxp_q4_to_int_roundup'),
        fn(fixed_h, 'fxp_q4_to_frac'), defines(fixed_h, ['FXP_Q4_FMT', 'FXP_Q4_ARGS']),
        defines(src(DISP / 'intel_dp.c'), ['DP_DSC_FEC_OVERHEAD_FACTOR', 'DP_DSC_PEAK_PIXEL_RATE',
                                            'DP_DSC_MAX_ENC_THROUGHPUT_0', 'DP_DSC_MAX_ENC_THROUGHPUT_1',
                                            'INTEL_DP_DSC_MAX_LINE_BUF_DEPTH']),
        *(fn(helper_h, n) for n in ['drm_dp_max_lane_count', 'drm_dp_sink_supports_dsc', 'drm_edp_dsc_sink_output_bpp',
                                    'drm_dp_dsc_sink_max_slice_width', 'drm_dp_dsc_sink_supports_format',
                                    'drm_dp_sink_supports_fec', 'drm_dp_is_uhbr_rate', 'drm_dp_has_quirk',
                                    'drm_dp_128b132b_supported']),
    ])


def registers():
    """The register macros the pasted code names: intel_vdsc_regs.h as is, the rest from i915_reg.h (resolved by
    predict_panel's register_defines over the final text)."""
    return strip_includes(src(DISP / 'intel_vdsc_regs.h'))


DP_FUNCS = [
    # link: rates, lanes, limits (as the panel harness), for an external SST sink
    'intel_dp_is_edp', 'intel_dp_link_symbol_size', 'intel_dp_link_symbol_clock', 'max_dprx_rate',
    'max_dprx_lane_count', 'intel_dp_set_default_sink_rates', 'intel_dp_set_dpcd_sink_rates', 'intel_dp_set_sink_rates',
    'intel_dp_set_default_max_sink_lane_count', 'intel_dp_set_max_sink_lane_count', 'intel_dp_rate_limit_len',
    'intel_dp_common_len_rate_limit', 'intel_dp_common_rate', 'intel_dp_max_common_rate',
    'intel_dp_max_source_lane_count', 'intel_dp_max_common_lane_count', 'forced_lane_count', 'forced_link_rate',
    'intel_dp_max_lane_count', 'intel_dp_min_lane_count', 'intel_dp_link_required', 'intel_dp_effective_data_rate',
    'intel_dp_max_link_data_rate', 'mtl_max_source_rate', 'vbt_max_link_rate', 'dg2_max_source_rate',
    'icl_max_source_rate', 'ehl_max_source_rate', 'intel_dp_set_source_rates', 'intersect_rates',
    'intel_dp_rate_index', 'intel_dp_set_common_rates', 'intel_dp_bw_fec_overhead', 'intel_dp_min_bpp',
    'intel_dp_output_bpp', 'intel_dp_max_bpp', 'has_seamless_m_n', 'intel_dp_mode_clock', 'intel_dp_compute_link_config_wide',
    'intel_dp_min_link_rate', 'intel_dp_max_link_rate', 'intel_dp_dsc_min_src_input_bpc',
    'intel_dp_dsc_max_src_input_bpc', 'intel_dp_dsc_compute_pipe_bpp_limits',
    'intel_dp_compute_config_link_bpp_limits', 'intel_dp_compute_config_limits', 'intel_dp_config_required_rate',
    # joiner, DSC, FEC
    'intel_dp_has_joiner', 'intel_dp_needs_joiner', 'intel_dp_num_joined_pipes', 'intel_dp_joiner_needs_dsc',
    'intel_dp_has_dsc', 'intel_dp_source_supports_fec', 'intel_dp_supports_fec', 'intel_dp_supports_dsc',
    'intel_dp_mode_to_fec_clock', 'small_joiner_ram_size_bits', 'bigjoiner_interface_bits', 'bigjoiner_bw_max_bpp',
    'small_joiner_ram_max_bpp', 'ultrajoiner_ram_bits', 'ultrajoiner_ram_max_bpp',
    'get_max_compressed_bpp_with_joiner', 'intel_dp_dsc_get_slice_count', 'intel_dp_dsc_compute_max_bpp',
    'intel_dp_source_dsc_version_minor', 'intel_dp_sink_dsc_version_minor', 'intel_dp_get_slice_height',
    'intel_dp_dsc_compute_params', 'intel_dp_dsc_supports_format', 'is_bw_sufficient_for_dsc_config',
    'dsc_compute_link_config', 'intel_dp_dsc_max_sink_compressed_bppx16', 'intel_dp_dsc_sink_min_compressed_bpp',
    'intel_dp_dsc_sink_max_compressed_bpp', 'dsc_src_min_compressed_bpp', 'dsc_src_max_compressed_bpp',
    'icl_dsc_compute_link_config', 'xelpd_dsc_compute_link_config', 'dsc_compute_compressed_bpp',
    'is_dsc_pipe_bpp_sufficient', 'intel_dp_force_dsc_pipe_bpp', 'intel_dp_dsc_compute_pipe_bpp',
    'intel_edp_dsc_compute_pipe_bpp', 'intel_dp_fec_compute_config', 'intel_dp_dsc_compute_config',
    'intel_dp_compute_link_config',
    # the sink's decompression enable (intel_ddi.c's pre-enable calls it before link training)
    'write_dsc_decompression_flag', 'intel_dp_sink_set_dsc_decompression', 'intel_dp_sink_set_dsc_passthrough',
    'intel_dp_dsc_aux_ref_count', 'intel_dp_dsc_aux_get_ref', 'intel_dp_sink_enable_decompression',
]


def code():
    dp = src(DISP / 'intel_dp.c')
    helper = src(DRM / 'display/drm_dp_helper.c')
    dsc_helper = src(DRM / 'display/drm_dsc_helper.c')
    vdsc = src(DISP / 'intel_vdsc.c')
    ddi = pp.forked(DISP / 'intel_ddi.c')   # E-DISP-FECRETRY (#127 X4)
    disp = src(DISP / 'intel_display.c')
    cdclk = src(DISP / 'intel_cdclk.c')
    return '\n'.join([
        # drm_dp_helper.c
        *(fn(helper, n) for n in ['drm_dp_bw_code_to_link_rate', 'dp_lttpr_common_cap', 'drm_dp_lttpr_count',
                                  'drm_dp_lttpr_max_link_rate', 'drm_dp_lttpr_max_lane_count',
                                  'drm_dp_bw_channel_coding_efficiency', 'drm_dp_max_dprx_data_rate',
                                  'drm_dp_dsc_sink_bpp_incr', 'drm_dp_dsc_sink_max_slice_count',
                                  'drm_dp_dsc_sink_line_buf_depth', 'drm_dp_dsc_sink_supported_input_bpcs']),
        # drm_dsc_helper.c: the PPS header and payload, the rate-control tables and computation
        strip_includes(span(dsc_helper, 'drm_dsc_dp_pps_header_init', 'drm_dsc_dump_config_main_params')),
        # intel_qp_tables.c
        strip_includes(src(DISP / 'intel_qp_tables.c')),
        # intel_cdclk.c: the maximum dot clock a pipe takes (intel_update_max_cdclk's last step)
        *(fn(cdclk, n) for n in ['intel_cdclk_ppc', 'intel_cdclk_guardband', 'intel_compute_max_dotclk']),
        # intel_display.c: joiner helpers
        *(fn(disp, n) for n in ['joiner_primary_pipe', 'is_bigjoiner', 'bigjoiner_primary_pipes',
                                'bigjoiner_secondary_pipes', 'ultrajoiner_primary_pipes', 'ultrajoiner_enable_pipes',
                                'intel_crtc_joined_pipe_mask', 'intel_crtc_num_joined_pipes',
                                'intel_crtc_is_joiner_secondary', 'intel_crtc_is_joiner_primary',
                                'intel_crtc_is_bigjoiner_primary', 'intel_crtc_is_bigjoiner_secondary',
                                'intel_crtc_is_ultrajoiner', 'intel_crtc_is_ultrajoiner_primary',
                                'intel_crtc_ultrajoiner_enable_needed']),
        # intel_dp.c
        between(dp, 'static const u8 valid_dsc_bpp[]', ';', True),
        between(dp, 'static const u8 valid_dsc_slicecount[]', ';', True),
        *(fn(dp, n) for n in DP_FUNCS),
        # intel_vdsc.c
        *(fn(vdsc, n) for n in ['intel_dsc_source_support', 'is_pipe_dsc', 'intel_vdsc_set_min_max_qp',
                                'calculate_rc_params', 'intel_dsc_slice_dimensions_valid', 'intel_dsc_compute_params',
                                'intel_dsc_get_vdsc_per_pipe', 'intel_dsc_get_num_vdsc_instances',
                                'intel_dsc_get_pps_reg', 'intel_dsc_pps_write', 'intel_dsc_pps_configure',
                                'intel_dsc_dp_pps_write', 'dss_ctl1_reg', 'dss_ctl2_reg', 'intel_dsc_enable',
                                'intel_vdsc_min_cdclk']),
        # intel_ddi.c: FEC
        *(fn(ddi, n) for n in ['tgl_dp_tp_transcoder', 'dp_tp_ctl_reg', 'dp_tp_status_reg', 'intel_dp_sink_set_fec_ready',
                               'read_fec_detected_status', 'wait_for_fec_detected', 'intel_ddi_wait_for_fec_status',
                               'intel_ddi_enable_fec', 'bsxe_ddi_wait_for_fec_live']),
    ])


def prototypes(text):
    """A declaration for every function definition in `text` (its head up to the body's brace)."""
    out = []
    for m in re.finditer(r'(?m)^((?:static |inline |const )*[A-Za-z_][\w \t\*]*\n?[A-Za-z_][\w \t\*]*?\b\w+\((?:[^;{}])*?\))\s*\n\{', text):
        if 'rc_parameters' not in m.group(1):   # get_rc_params: its struct is pasted with it
            out.append(m.group(1) + ';')
    return '\n'.join(out)


def register_defines(text):
    """As predict_panel.register_defines, over i915_reg.h only (the DSC registers are pasted whole)."""
    saved = pp.REG_HEADERS
    pp.REG_HEADERS = [I915_REG]
    try:
        return pp.register_defines(text)
    finally:
        pp.REG_HEADERS = saved


def build(out_dir):
    text = (HERE / 'DscPredict.c').read_text()
    body = code()
    for marker, body in (('// ACTUAL_HEADERS', headers()), ('// ACTUAL_REGISTERS', registers()),
                         ('// ACTUAL_CODE', prototypes(body) + '\n' + body)):
        assert marker in text, marker
        text = text.replace(marker, body)
    marker = '// ---- doubles'
    text = text.replace(marker, register_defines(text) + '\n' + marker)
    fixture = Path(out_dir) / 'DscPredict.c'
    fixture.write_text(text)
    exe = Path(out_dir) / 'dsc-predict'
    r = subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-fno-sanitize=shift-base,alignment', '-Wall', '-Werror', '-Wno-unused-function',
                        '-Wno-unused-variable', '-Wno-unused-const-variable', '-Wno-unused-but-set-variable',
                        '-Wno-pointer-sign', '-Wno-gnu-variable-sized-type-not-at-end', '-ferror-limit=40',
                        '-I' + str(HERE.parent / 'panel'), str(fixture), '-o', str(exe)],
                       capture_output=True, text=True)
    return exe, r


def main(argv):
    with tempfile.TemporaryDirectory() as d:
        exe, r = build(d)
        if r.returncode:
            sys.stderr.write(r.stderr)
            return r.returncode
        r = subprocess.run([str(exe), *argv], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        return r.returncode


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
