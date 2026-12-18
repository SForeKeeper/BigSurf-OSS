"""Exercise the display build's timeout, GT reset and surviving queue replay against hardware doubles."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def section(source, first, after):
    start = source.index(first)
    return source[start:source.index(after, start)]


def main():
    build = Path(sys.argv[1])
    xe = build / "src/vendor/linux-6.14/drivers/gpu/drm/xe"
    gt = (xe / "xe_gt.c").read_text()
    guc = (xe / "xe_guc_submit.c").read_text()
    reset = section(gt, "static int do_gt_restart(", "void xe_gt_suspend_prepare(")
    timeout = section(guc, "static enum drm_gpu_sched_stat\nguc_exec_queue_timedout_job(",
                      "static void __guc_exec_queue_fini_async(")
    check = section(guc, "#define ADJUST_FIVE_PERCENT", "static void enable_scheduling(")
    notification = section(guc, "int xe_guc_exec_queue_reset_handler(", "/*\n * xe_guc_error_capture_handler")
    scheduler = (xe / "xe_gpu_scheduler.h").read_text()
    rings = (xe / "xe_ring_ops.c").read_text()
    lrc = (xe / "xe_lrc.c").read_text()
    drm = (build / "src/vendor/drm-kmod/drivers/gpu/drm/scheduler/sched_main.c").read_text()
    scratch = section((xe / "xe_guc_submit_types.h").read_text(),
                      "#define WQ_STATUS_ACTIVE", "struct pending_list_snapshot")
    replay = "".join((
        section(lrc, "static void __xe_lrc_write_ring(", "u64 xe_lrc_descriptor("),
        section(rings, "static u32 preparser_disable(", "static int emit_aux_table_inv("),
        section(rings, "static int emit_user_interrupt(", "static int emit_flush_invalidate("),
        section(rings, "static int emit_store_imm_ppgtt_posted(", "static int emit_render_cache_flush("),
        section(rings, "static int emit_copy_timestamp(", "/* for engines"),
        section(guc, "static void wq_item_append(", "static void guc_exec_queue_free_job("),
        section(drm, "static void drm_sched_job_done_cb(", "/**"),
        section(scheduler, "static inline void xe_sched_resubmit_jobs(", "static inline bool"),
        section(scheduler, "static inline\nstruct xe_sched_job *xe_sched_first_pending_job(", "static inline int"),
        section(rings, "static void __emit_job_gen12_simple(", "static bool has_aux_ccs("),
        section(rings, "static void emit_job_gen12_copy(", "static void emit_job_gen12_video("),
        section(guc, "static void guc_exec_queue_start(", "int xe_guc_submit_start("),
    ))
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        (tmp / "production.inc").write_text(reset + check + timeout + notification)
        (tmp / "replay.inc").write_text(replay)
        (tmp / "scratch.inc").write_text(scratch)
        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        if "E-TEST-GUC-ACK" in timeout:
            flags.append("-DRESET_DRILL=1")
        for name in ("ResetHandoffTests", "ResetReplayTests"):
            exe = tmp / name
            subprocess.run(["xcrun", "clang", *flags, "-I", tmp, "-I", xe, Path(__file__).with_name(name + ".c"),
                            "-o", exe], check=True)
            subprocess.run([exe], check=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))


if __name__ == "__main__":
    main()
