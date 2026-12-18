"""#47/#45 xe internal I1: build PanelPredict.c with Linux's own display code pasted in, and run it on panel inputs.

PLAN-xe-internal.md section 7.1 (I1) and section 6.1 (R0 inputs). The vendored drm-kmod tree is the code xe's
display compiles; every decision the harness prints is made by a function cut from it: EDID modes (drm_edid.c,
drm_displayid.c, drm_modes.c), fixed modes (intel_panel.c), link rate/lanes/bpp (intel_dp.c, drm_dp_helper.c),
M/N and the fastset compare helpers (intel_display.c), CDCLK selection and readout (intel_cdclk.c,
skl_universal_plane.c), backlight path (intel_backlight.c, intel_dp_aux_backlight.c), Panel Replay sink support
(intel_psr.c, intel_alpm.c), VBT parsing (intel_bios.c). panel_double.h and PanelPredict.c hold the doubles.

Run: python3 -I kexts/BigSurfXe/tests/kms/panel/predict_panel.py --edid EDID [--dpcd F] [--vbt F] [--regs ..]
"""
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
KEXT = HERE.parents[2]
DRM = KEXT / 'vendor/drm-kmod/drivers/gpu/drm'
INC = KEXT / 'vendor/drm-kmod/include'
DISP = DRM / 'i915/display'


def src(path):
    return Path(path).read_text()


def forked(path):
    """A vendored file with the fork edits the build applies to it (kexts/BigSurfXe/fork_edits.py, as
    tools/fork-xe.py applies them)."""
    fork_xe = KEXT.parents[1] / 'tools/fork-xe.py'
    rel = str(Path(path).relative_to(KEXT))
    text = src(path)
    if fork_xe.is_file():
        spec = importlib.util.spec_from_file_location('fork_xe', fork_xe)
        fx = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fx)
        for e in fx.load(KEXT / 'fork_edits.py'):
            if e.path == rel:
                text, _ = fx._apply_one(text, e)
        return text
    import runpy
    from collections import namedtuple
    Edit = namedtuple('Edit', 'id path old new count reason source')
    Cut = namedtuple('Cut', 'id path start end replacement reason source')
    for e in runpy.run_path(str(KEXT / 'fork_edits.py'), init_globals={'Edit': Edit, 'Cut': Cut})['EDITS']:
        if e.path != rel:
            continue
        if isinstance(e, Edit):
            assert text.count(e.old) == e.count, (e.id, rel)
            text = text.replace(e.old, e.new)
        else:
            i, j = text.index(e.start), text.index(e.end)
            assert i < j, (e.id, rel)
            text = text[:i] + e.replacement + text[j:]
    return text


def between(text, start, end, include_end=False):
    a = text.index(start)
    b = text.index(end, a + len(start))
    return text[a:b + (len(end) if include_end else 0)]


def strip_includes(text):
    return '\n'.join('' if line.startswith('#include') else line for line in text.splitlines())


def fn(text, name):
    if name.startswith('TYPEDEF_'):
        return re.search(r'(?m)^typedef [^\n]*\b' + name[8:] + r'\b[^\n]*', text).group(0)
    """The definition of function `name` (return type line included), through its closing brace at column 0."""
    m = re.search(r'(?m)^(?:[A-Za-z_][\w \t\*]*\n)?(?:[A-Za-z_][\w \t\*]*?[ \t\*])?' + re.escape(name) +
                  r'\((?:[^;{}])*?\)\s*\n\{', text)
    if not m:
        raise KeyError(name)
    end = text.index('\n}\n', m.end()) + 3
    return text[m.start():end]


def array(text, name):
    m = re.search(r'(?m)^(?:static )?const [^\n=;]*\b' + re.escape(name) + r'\[\][^\n]*=\s*\{', text)
    if not m:
        raise KeyError(name)
    return text[m.start():text.index('\n};\n', m.end()) + 4]


def struct(text, tag):
    a = text.index(tag + ' {')
    a = text.rindex('\n', 0, a) + 1
    end = re.compile(r'\n}[^\n;]*;\n').search(text, a)
    return text[a:end.end()]


def defines(text, names):
    out = []
    for name in names:
        m = re.search(r'(?m)^#define\s+' + re.escape(name) + r'\b(?:[^\n]*\\\n)*[^\n]*', text)
        if not m:
            raise KeyError(name)
        out.append(m.group(0))
    return '\n'.join(out)


def headers():
    mode_h = src(INC / 'uapi/drm/drm_mode.h')
    modes_h = src(INC / 'drm/drm_modes.h')
    fixed_h = src(INC / 'drm/drm_fixed.h')
    helper_h = src(INC / 'drm/display/drm_dp_helper.h')
    types_h = src(DISP / 'intel_display_types.h')
    return '\n'.join([
        between(mode_h, '#define DRM_DISPLAY_MODE_LEN', '#define  DRM_MODE_FLAG_ALL'),
        defines(mode_h, ['DRM_MODE_CONNECTOR_DisplayPort', 'DRM_MODE_CONNECTOR_eDP', 'DRM_MODE_CONNECTOR_DSI']),
        'enum hdmi_picture_aspect { HDMI_PICTURE_ASPECT_NONE, HDMI_PICTURE_ASPECT_4_3, HDMI_PICTURE_ASPECT_16_9,'
        ' HDMI_PICTURE_ASPECT_64_27, HDMI_PICTURE_ASPECT_256_135, HDMI_PICTURE_ASPECT_RESERVED };',
        between(modes_h, 'enum drm_mode_status {', 'struct drm_connector;\nstruct drm_cmdline_mode;'),
        strip_includes(src(INC / 'drm/drm_edid.h')),
        strip_includes(src(DRM / 'drm_displayid_internal.h')),
        strip_includes(src(INC / 'drm/display/drm_dp.h')),
        fn(fixed_h, 'fxp_q4_from_int'), fn(fixed_h, 'fxp_q4_to_int'), fn(fixed_h, 'fxp_q4_to_int_roundup'),
        fn(fixed_h, 'fxp_q4_to_frac'), defines(fixed_h, ['FXP_Q4_FMT', 'FXP_Q4_ARGS']),
        defines(src(DISP / 'intel_psr.h'), ['CAN_PANEL_REPLAY']),
        defines(src(DISP / 'intel_dp.c'), ['DP_DSC_FEC_OVERHEAD_FACTOR']),
        fn(helper_h, 'drm_dp_max_lane_count'), fn(helper_h, 'drm_dp_128b132b_supported'),
        fn(helper_h, 'drm_dp_sink_can_do_video_without_timing_msa'), fn(helper_h, 'drm_edp_backlight_supported'),
        between(helper_h, 'enum drm_dp_quirk {', '};', True), fn(helper_h, 'drm_dp_has_quirk'), fn(helper_h, 'drm_dp_is_uhbr_rate'),
        strip_includes(src(DISP / 'intel_bios.h')),
        '#define _INTEL_BIOS_PRIVATE',
        strip_includes(src(DISP / 'intel_vbt_defs.h')),
        struct(types_h, 'struct intel_pps_delays'),
        between(types_h, 'enum drrs_type {', '};', True),
    ])


def types():
    types_h = src(DISP / 'intel_display_types.h')
    limits_h = src(DISP / 'intel_display_limits.h')
    utils_h = src(KEXT / 'vendor/linux-6.14/drivers/gpu/drm/i915/i915_utils.h')
    return '\n'.join([
        'enum drm_panel_orientation { DRM_MODE_PANEL_ORIENTATION_UNKNOWN = -1, DRM_MODE_PANEL_ORIENTATION_NORMAL = 0,'
        ' DRM_MODE_PANEL_ORIENTATION_BOTTOM_UP, DRM_MODE_PANEL_ORIENTATION_LEFT_UP,'
        ' DRM_MODE_PANEL_ORIENTATION_RIGHT_UP };',
        between(limits_h, 'enum pipe {', '};', True),
        between(limits_h, 'enum port {', '};', True),
        between(limits_h, 'enum transcoder {', '};', True),
        between(src(DISP / 'intel_display.h'), 'enum phy {', '};', True),
        defines(utils_h, ['range_overflows', 'range_overflows_t', 'range_overflows_end', 'range_overflows_end_t']),
        struct(types_h, 'struct intel_link_m_n'),
        struct(src(DISP / 'intel_cdclk.h'), 'struct intel_cdclk_config'),
        struct(src(DISP / 'intel_cdclk.c'), 'struct intel_cdclk_vals'),
        between(src(DRM / 'i915/soc/intel_pch.h'), 'enum intel_pch {', '};', True),
        struct(types_h, 'struct intel_vbt_panel_data'),
        struct(src(DISP / 'intel_display_core.h'), 'struct intel_vbt_data'),
    ])


EDID_FUNCS = [
    'edid_hfeeodb_block_count', 'edid_extension_block_count', 'edid_block_count', 'edid_size_by_blocks', 'edid_size',
    'edid_block_data', 'edid_extension_block_data', '__drm_edid_block_count', 'drm_edid_block_count',
    'drm_edid_extension_block_count', 'drm_edid_block_data', 'drm_edid_extension_block_data', 'drm_edid_iter_begin', '__drm_edid_iter_next',
    'drm_edid_iter_end', 'edid_block_tag', 'cea_revision', 'cea_db_collection_size', 'cea_db_tag',
    'cea_db_payload_len', 'cea_db_data', 'cea_db_is_extended_tag', 'cea_db_is_hdmi_forum_eeodb',
    'edid_hfeeodb_extension_block_count', 'is_display_descriptor', 'is_detailed_timing_descriptor',
    'TYPEDEF_detailed_cb',
    'cea_for_each_detailed_block', 'vtb_for_each_detailed_block', 'drm_for_each_detailed_block',
    'drm_edid_get_panel_id', 'match_identity',
    'drm_edid_match', 'drm_edid_get_product_id', 'edid_get_quirks', 'drm_mode_do_interlace_quirk', 'drm_edid_find_extension',
]
EDID_MODE_FUNCS = [
    'drm_mode_detailed', 'do_detailed_mode', 'add_detailed_modes', 'drm_mode_displayid_detailed',
    'add_displayid_detailed_1_modes', 'add_displayid_detailed_modes', 'is_rb', 'get_monitor_range',
    'drm_get_monitor_range', 'drm_reset_display_info', 'update_displayid_info', 'drm_edid_is_digital',
    'update_display_info',
]


def code():
    modes = src(DRM / 'drm_modes.c')
    edid = src(DRM / 'drm_edid.c')
    dp = src(DISP / 'intel_dp.c')
    disp = src(DISP / 'intel_display.c')
    helper = src(DRM / 'display/drm_dp_helper.c')
    cdclk = src(DISP / 'intel_cdclk.c')
    panel = forked(DISP / 'intel_panel.c')   # E-DISP-LRR (#121 B1)
    vrr = forked(DISP / 'intel_vrr.c')       # E-DISP-VRR-FLOOR, E-DISP-VRR-ADL (#839), E-DISP-VRR-JOINER (#968)
    aux_bl = src(DISP / 'intel_dp_aux_backlight.c')
    parts = [
        # drm_modes.c
        *(fn(modes, n) for n in ['drm_mode_create', 'drm_mode_destroy', 'drm_mode_probed_add', 'drm_mode_set_name',
                                 'drm_mode_vrefresh', 'drm_mode_set_crtcinfo', 'drm_mode_copy', 'drm_mode_duplicate',
                                 'drm_mode_match_timings', 'drm_mode_match_clock', 'drm_mode_match_flags',
                                 'drm_mode_match_3d_flags', 'drm_mode_match_aspect_ratio', 'drm_mode_match',
                                 'drm_mode_equal', 'drm_mode_compare', 'drm_mode_sort',
                                 'drm_connector_list_update']),
        # drm_edid.c: EDID block access, quirks, detailed and DisplayID modes, display info
        between(edid, '#define EDID_QUIRK_PREFER_LARGE_60', 'static const struct drm_display_mode drm_dmt_modes[]'),
        defines(edid, ['EDID_DETAILED_TIMINGS']),
        between(edid, '#define CTA_DB_AUDIO', '#define EDID_BASIC_AUDIO'),
        struct(edid, 'struct cea_db'),
        struct(edid, 'struct drm_edid'),
        struct(edid, 'struct drm_edid_iter'),
        defines(edid, ['drm_edid_iter_for_each']),
        'static int edid_hfeeodb_extension_block_count(const struct edid *edid);',
        *(fn(edid, n) for n in EDID_FUNCS),
        # drm_displayid.c
        strip_includes(src(DRM / 'drm_displayid.c')),
        *(fn(edid, n) for n in EDID_MODE_FUNCS),
        # intel_panel.c, intel_vrr.c
        defines(vrr, ['FIXED_POINT_PRECISION', 'CMRR_PRECISION_TOLERANCE']),
        'bool intel_dp_is_edp(struct intel_dp *intel_dp);   /* intel_dp.h; defined below */',
        # intel_display.c's joiner helpers, which E-DISP-VRR-JOINER calls (#968)
        *(fn(disp, n) for n in ['joiner_primary_pipe', 'intel_crtc_is_joiner_secondary']),
        *(fn(vrr, n) for n in ['intel_vrr_is_capable', 'intel_vrr_is_in_range', 'intel_vrr_possible',
                               'is_cmrr_frac_required', 'cmrr_get_vtotal', 'intel_vrr_compute_config',
                               'intel_vrr_compute_config_late']),
        # #968 VRR12: the transcoder programming, against PanelPredict.c's recording MMIO double
        between(forked(DISP / 'intel_vrr_regs.h'), '/* VRR registers */', '#endif /* __INTEL_VRR_REGS__ */'),
        *(fn(vrr, n) for n in ['intel_vrr_vblank_exit_length', 'bsxe_vrr_requested', 'intel_vrr_vmin_vblank_start',
                               'intel_vrr_vmax_vblank_start', 'trans_vrr_ctl', 'intel_vrr_set_transcoder_timings',
                               'bsxe_send_vrr_push', 'intel_vrr_send_push', 'intel_vrr_is_push_sent',
                               'intel_vrr_enable',
                               'intel_vrr_disable']),
        *(fn(panel, n) for n in ['intel_panel_preferred_fixed_mode', 'is_best_fixed_mode', 'intel_panel_fixed_mode',
                                 'is_alt_drrs_mode', 'is_alt_fixed_mode', 'intel_panel_highest_mode', 'intel_panel_downclock_mode',
                                 'intel_panel_get_modes', 'intel_panel_drrs_type', 'intel_panel_compute_config',
                                 'intel_panel_add_edid_alt_fixed_modes', 'intel_panel_add_edid_preferred_mode',
                                 'intel_panel_destroy_probed_modes', 'intel_panel_add_edid_fixed_modes']),
        # drm_dp_helper.c
        *(fn(helper, n) for n in ['drm_dp_bw_code_to_link_rate', 'dp_lttpr_common_cap', 'drm_dp_lttpr_count', 'drm_dp_lttpr_max_link_rate',
                                  'drm_dp_lttpr_max_lane_count', 'drm_dp_bw_channel_coding_efficiency',
                                  'drm_dp_max_dprx_data_rate',
                                  'drm_dp_as_sdp_supported']),   # #843 --dp
        # intel_dp.c
        *(fn(dp, n) for n in ['intel_dp_is_edp', 'intel_dp_link_symbol_size', 'intel_dp_link_symbol_clock',
                              'max_dprx_rate', 'max_dprx_lane_count', 'intel_dp_set_default_sink_rates',
                              'intel_dp_set_dpcd_sink_rates', 'intel_dp_set_sink_rates',
                              'intel_dp_set_default_max_sink_lane_count', 'intel_dp_set_max_sink_lane_count',
                              'intel_dp_rate_limit_len', 'intel_dp_common_len_rate_limit', 'intel_dp_common_rate',
                              'intel_dp_max_common_rate', 'intel_dp_max_source_lane_count',
                              'intel_dp_max_common_lane_count', 'forced_lane_count', 'forced_link_rate', 'intel_dp_max_lane_count',
                              'intel_dp_min_lane_count', 'intel_dp_link_required', 'intel_dp_effective_data_rate',
                              'intel_dp_max_link_data_rate', 'dg2_max_source_rate', 'icl_max_source_rate', 'ehl_max_source_rate',
                              'mtl_max_source_rate', 'vbt_max_link_rate',
                              'intel_dp_set_source_rates', 'intersect_rates', 'intel_dp_rate_index',
                              'intel_dp_set_common_rates', 'intel_dp_bw_fec_overhead',
                              'intel_dp_min_bpp', 'intel_dp_output_bpp', 'intel_dp_max_bpp', 'has_seamless_m_n',
                              'intel_dp_mode_clock', 'intel_dp_compute_link_config_wide',
                              'intel_dp_min_link_rate', 'intel_dp_max_link_rate', 'intel_dp_dsc_min_src_input_bpc',
                              'intel_dp_dsc_max_src_input_bpc', 'intel_dp_dsc_compute_pipe_bpp_limits',
                              'intel_dp_compute_config_link_bpp_limits', 'intel_dp_compute_config_limits',
                              'intel_edp_set_sink_rates', 'intel_dp_initial_fastset_check']),
        # intel_display.c
        *(fn(disp, n) for n in ['intel_reduce_m_n_ratio', 'compute_m_n', 'intel_link_compute_m_n',
                                'intel_dotclock_calculate', 'intel_fuzzy_clock_check', 'intel_compare_link_m_n',
                                'compute_sink_pipe_bpp', 'compute_baseline_pipe_bpp']),
        # #868: intel_dp_drrs_compute_config's decision (intel_display.c, intel_drrs.c, intel_dp.c)
        fn(disp, 'intel_cpu_transcoder_has_m2_n2'),
        # the double's drm_i915_private is intel_display itself
        fn(src(DISP / 'intel_drrs.c'), 'intel_cpu_transcoder_has_drrs').replace('&i915->display', 'i915'),
        fn(dp, 'can_enable_drrs'),
        # intel_cdclk.c, skl_universal_plane.c
        array(cdclk, 'xe2lpd_cdclk_table'),
        between(cdclk, 'static const int cdclk_squash_len', ';', True),
        *(fn(cdclk, n) for n in ['cdclk_squash_divider', 'cdclk_divider', 'bxt_calc_cdclk', 'bxt_calc_cdclk_pll_vco',
                                 'intel_cdclk_ppc', 'intel_cdclk_guardband', 'intel_pixel_rate_to_cdclk',
                                 'intel_planes_min_cdclk', 'intel_crtc_compute_min_cdclk', 'icl_readout_refclk',
                                 'bxt_de_pll_readout', 'bxt_get_cdclk', 'bxt_cdclk_cd2x_pipe',
                                 'bxt_cdclk_cd2x_div_sel', 'cdclk_squash_waveform', 'skl_cdclk_decimal',
                                 'mdclk_source_is_cdclk_pll', 'xe2lpd_mdclk_source_sel', 'bxt_cdclk_ctl',
                                 'bxt_sanitize_cdclk']),
        *(fn(src(DISP / 'skl_universal_plane.c'), n) for n in ['glk_plane_ratio', 'glk_plane_min_cdclk']),
        # backlight selection
        between(aux_bl, '#define INTEL_EDP_HDR_TCON_CAP0', '/* Intel EDP backlight callbacks */')
        if '/* Intel EDP backlight callbacks */' in aux_bl else '',
        *(fn(aux_bl, n) for n in ['intel_dp_aux_supports_hdr_backlight',
                                  'intel_dp_aux_supports_vesa_backlight', 'intel_dp_aux_init_backlight_funcs']),
        fn(src(DISP / 'intel_backlight.c'), 'intel_backlight_init_funcs'),
        # Panel Replay / ALPM sink caps, PCH, VRR
        *(fn(src(DISP / 'intel_alpm.c'), n) for n in ['intel_alpm_aux_less_wake_supported', 'intel_alpm_init_dpcd']),
        *(fn(src(DISP / 'intel_psr.c'), n) for n in ['_panel_replay_init_dpcd', 'intel_psr_init_dpcd']),
    ]
    return '\n'.join(parts)


def fn_start(text, name):
    body = fn(text, name)
    return text.index(body)


def span(text, first, stop):
    """From function `first` up to (not including) function `stop`."""
    return text[fn_start(text, first):fn_start(text, stop)]


def vbt():
    """intel_bios.c without the DSI/MIPI sequence parsers (port A is eDP) and without the VBT sources (OpRegion,
    firmware file, option ROM): intel_bios_get_vbt in PanelPredict.c returns the --vbt bytes."""
    bios = src(DISP / 'intel_bios.c')
    return '\n'.join([
        between(bios, 'struct intel_bios_encoder_data {', '/* Get BDB block size given a pointer to Block ID. */'),
        span(bios, '_get_blocksize', 'parse_dsi_backlight_ports'),
        span(bios, 'parse_compression_parameters', 'firmware_get_vbt'),
        span(bios, 'intel_bios_init', 'intel_bios_driver_remove'),
        *(fn(bios, n) for n in ['intel_bios_encoder_data_lookup', 'intel_bios_dp_boost_level',
                                'intel_bios_hdmi_boost_level', 'intel_bios_encoder_supports_dp_dual_mode',
                                'intel_bios_encoder_supports_typec_usb', 'intel_bios_encoder_supports_tbt']),
    ])


REG_HEADERS = [KEXT / 'vendor/linux-6.14/drivers/gpu/drm/i915/i915_reg.h', DISP / 'skl_watermark_regs.h',
               DISP / 'intel_gmbus.h']


def register_defines(text):
    """#defines from the register headers for every upper-case name the pasted code uses and nothing defines."""
    regs = '\n'.join(src(p) for p in REG_HEADERS)
    table = {}
    for m in re.finditer(r'(?m)^#define\s+([A-Z_][A-Za-z0-9_]*)\b((?:[^\n]*\\\n)*[^\n]*)', regs):
        table.setdefault(m.group(1), m.group(0))
    defined = set(re.findall(r'(?m)^\s*#\s*define\s+(\w+)', text))
    out, seen = [], set()
    pending = set(re.findall(r'\b[A-Z_][A-Za-z0-9_]{2,}\b', text))
    while pending:
        name = pending.pop()
        if name in seen or name in defined or name not in table:
            continue
        seen.add(name)
        out.append(table[name])
        pending |= set(re.findall(r'\b[A-Z_][A-Za-z0-9_]{2,}\b', table[name].split(None, 2)[2] if
                                  len(table[name].split(None, 2)) > 2 else ''))
    return '\n'.join(sorted(out))


def build(out_dir):
    text = (HERE / 'PanelPredict.c').read_text()
    for marker, body in (('// ACTUAL_HEADERS', headers()), ('// ACTUAL_TYPES', types()), ('// ACTUAL_CODE', code()),
                         ('// ACTUAL_VBT', vbt())):
        assert marker in text, marker
        text = text.replace(marker, body)
    marker = '// ---- DRM core doubles'
    text = text.replace(marker, register_defines(text) + '\n' + marker)
    fixture = Path(out_dir) / 'PanelPredict.c'
    fixture.write_text(text)
    exe = Path(out_dir) / 'panel-predict'
    r = subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-fno-sanitize=shift-base,alignment', '-Wall', '-Werror', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-const-variable',
                        '-Wno-unused-but-set-variable', '-Wno-pointer-sign', '-Wno-gnu-variable-sized-type-not-at-end', '-ferror-limit=40',
                        '-I' + str(HERE), '-I' + str(KEXT / 'glue/include'), str(fixture), '-o', str(exe)], capture_output=True, text=True)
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
