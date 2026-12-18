#!/bin/bash
# #782 / #458 E4.1: bounded R-run H.264 readout, without another decode.
# Deploy this file beside bsv-ram-feed and ffmpeg on the Surface.
set -euo pipefail

usage() {
    printf '%s\n' \
        'Usage: video-decode-check.sh run INPUT NEW_CASE BIN_DIR DRIVER_DIR' \
        '       video-decode-check.sh record-existing INPUT NV12 NEW_CASE DRIVER_FILE DECODER_EXIT BOOT_UUID WIDTH HEIGHT REQUESTED_FRAMES' >&2
    exit 64
}
sha256() { shasum -a 256 "$1" | cut -d ' ' -f 1; }
fixed_input=8617f5ced5568e7e2d245adc53552bf5a0fe3af3424b8f4c267e62a7296e231e
fixed_output=bbb7e3ef4a76dea3614f44e96be6aba20cfdadbf0f5dd787deddeab553de5f04

# Shared by live decoding and host checks of preserved, real GPU output.
# The caller has exclusively created case_dir; never replace earlier evidence.
record() {
    output_sha=missing
    output_bytes=0
    if [ -f "$output" ]; then
        output_sha=$(sha256 "$output")
        output_bytes=$(wc -c < "$output" | tr -d '[:space:]')
    fi
    frame_bytes=$((width * height * 3 / 2))
    output_frames=$((output_bytes / frame_bytes))
    trailing_bytes=$((output_bytes % frame_bytes))
    reference_sha=not-applicable
    result=unverified-input-or-geometry
    check_exit=3
    if [ "$input_sha" = "$fixed_input" ] && [ "$width" -eq 1280 ] && \
       [ "$height" -eq 720 ] && [ "$requested_frames" -eq 30 ]; then
        reference_sha=$fixed_output
        result=mismatch
        check_exit=2
        if [ "$output_sha" = "$reference_sha" ] && [ "$output_bytes" -eq 41472000 ]; then
            result=verified
            check_exit=0
        fi
    fi
    reference_check=$result
    if [ "$decoder_exit" -ne 0 ]; then
        result=decoder-failed
        check_exit=1
    fi
    {
        printf 'input=%s\ninput_sha256=%s\n' "$input" "$input_sha"
        printf 'output=%s\noutput_sha256=%s\n' "$output" "$output_sha"
        printf 'pixel_format=nv12\nwidth=%s\nheight=%s\nrequested_frames=%s\n' "$width" "$height" "$requested_frames"
        printf 'output_bytes=%s\noutput_frames=%s\ntrailing_bytes=%s\n' "$output_bytes" "$output_frames" "$trailing_bytes"
        printf 'boot_uuid=%s\ndriver=%s\ndriver_sha256=%s\n' "$boot_uuid" "$driver" "$driver_sha"
        printf 'decoder_exit=%s\nreference_sha256=%s\nreference_check=%s\nresult=%s\ncheck_exit=%s\n' "$decoder_exit" "$reference_sha" "$reference_check" "$result" "$check_exit"
    } > "$case_dir/decode-check.txt"
    printf 'decode-check: %s (reference %s; decoder exit %s); evidence: %s/decode-check.txt\n' "$result" "$reference_check" "$decoder_exit" "$case_dir"
    return "$check_exit"
}

[ "$#" -ge 1 ] || usage
mode=$1
shift
case "$mode" in
    run)
        [ "$#" -eq 4 ] || usage
        input=$1 case_dir=$2 bin_dir=$3 driver_dir=$4
        driver=$driver_dir/iHD_drv_video.so
        [ -f "$input" ] && [ -f "$driver" ] || usage
        [ -x "$bin_dir/bsv-ram-feed" ] && [ -x "$bin_dir/ffmpeg" ] || usage
        # Capture launch identity before the decoder can access either file.
        input_sha=$(sha256 "$input")
        driver_sha=$(sha256 "$driver")
        boot_uuid=$(sysctl -n kern.bootsessionuuid)
        [ -n "$boot_uuid" ] || exit 1
        width=1280 height=720 requested_frames=30
        mkdir "$case_dir"
        output=$case_dir/decode720-hw.nv12
        decoder_exit=0
        env LIBVA_DRIVER_NAME=iHD LIBVA_DRIVERS_PATH="$driver_dir" \
            "$bin_dir/bsv-ram-feed" --timeout-seconds 90 "$input" -- "$bin_dir/ffmpeg" \
            -nostdin -hide_banner -v verbose -init_hw_device vaapi=bs:/dev/dri/renderD128 \
            -hwaccel vaapi -hwaccel_device bs -hwaccel_output_format vaapi -f h264 -i pipe:0 \
            -vf hwdownload,format=nv12 -frames:v 30 -an -c:v rawvideo -f rawvideo -n "$output" \
            > "$case_dir/decode720-hw.stdout.log" 2> "$case_dir/decode720-hw.log" || decoder_exit=$?
        ;;
    record-existing)
        [ "$#" -eq 9 ] || usage
        input=$1 output=$2 case_dir=$3 driver=$4 decoder_exit=$5 boot_uuid=$6
        width=$7 height=$8 requested_frames=$9
        [ -f "$input" ] && [ -f "$driver" ] && [ -n "$boot_uuid" ] || usage
        [[ "$decoder_exit" =~ ^(0|[1-9][0-9]{0,2})$ ]] || usage
        [[ "$width" =~ ^[1-9][0-9]{0,4}$ ]] || usage
        [[ "$height" =~ ^[1-9][0-9]{0,4}$ ]] || usage
        [[ "$requested_frames" =~ ^[1-9][0-9]{0,5}$ ]] || usage
        [ "$decoder_exit" -le 255 ] && [ $((width % 2)) -eq 0 ] && \
            [ $((height % 2)) -eq 0 ] || usage
        input_sha=$(sha256 "$input")
        driver_sha=$(sha256 "$driver")
        mkdir "$case_dir"
        ;;
    *) usage ;;
esac
record
