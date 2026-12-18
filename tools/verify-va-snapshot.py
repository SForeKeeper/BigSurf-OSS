#!/usr/bin/env python3
"""Measure #461's single captured BGRA snapshot against its decoded HEVC frame.

Host-side only, after one Surface run. Thresholds fixed before that run:
PSNR average >=32dB, Y >=35dB, SSIM All >=0.950. The reference is the SAME
retained screenshot, dumped only after the encoder child has exited.
"""
import argparse
import json
import re
from pathlib import Path
import subprocess


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--bgra', type=Path, required=True)
    p.add_argument('--hevc', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    commands = []

    def run(command, name):
        commands.append(command)
        result = subprocess.run(command, capture_output=True, text=True, check=False)
        (out / name).write_text(result.stdout + result.stderr)
        result.check_returncode()
        return result.stdout

    bgra, hevc = str(args.bgra.resolve()), str(args.hevc.resolve())
    assert args.bgra.stat().st_size == 1920 * 1088 * 4, 'reference must be packed 1920x1088 BGRA'
    stream = json.loads(run(['ffprobe', '-v', 'error', '-count_frames', '-select_streams', 'v:0',
        '-show_entries', 'stream=width,height,nb_read_frames', '-of', 'json', hevc], 'probe.log'))['streams'][0]
    assert (stream['width'], stream['height'], int(stream['nb_read_frames'])) == (1920, 1088, 300), stream
    ref, decoded = str(out / 'reference.yuv'), str(out / 'decoded-first.yuv')
    run(['ffmpeg', '-nostdin', '-v', 'warning', '-f', 'rawvideo', '-pixel_format', 'bgra',
         '-video_size', '1920x1088', '-i', bgra, '-vf',
         'scale=in_range=pc:out_range=tv:out_color_matrix=bt709,format=yuv420p',
         '-frames:v', '1', '-f', 'rawvideo', ref], 'reference.log')
    run(['ffmpeg', '-nostdin', '-v', 'warning', '-i', hevc, '-frames:v', '1',
         '-pix_fmt', 'yuv420p', '-f', 'rawvideo', decoded], 'decode.log')
    inputs = ['ffmpeg', '-nostdin', '-v', 'warning', '-f', 'rawvideo', '-pixel_format', 'yuv420p',
              '-video_size', '1920x1088', '-i', decoded, '-f', 'rawvideo', '-pixel_format', 'yuv420p',
              '-video_size', '1920x1088', '-i', ref]
    psnr_path, ssim_path = out / 'psnr.txt', out / 'ssim.txt'
    run(inputs + ['-lavfi', 'psnr=stats_file=' + str(psnr_path), '-frames:v', '1', '-f', 'null', '-'], 'psnr.log')
    run(inputs + ['-lavfi', 'ssim=stats_file=' + str(ssim_path), '-frames:v', '1', '-f', 'null', '-'], 'ssim.log')
    psnr = dict(re.findall(r'(psnr_\w+):([\d.]+|inf)', psnr_path.read_text()))
    ssim = float(re.search(r'All:([\d.]+)', ssim_path.read_text()).group(1))
    metrics = {'psnr_average_db': float(psnr['psnr_avg']), 'psnr_y_db': float(psnr['psnr_y']),
               'ssim_all': ssim, 'width': 1920, 'height': 1088, 'decoded_frames': 300}
    metrics['accepted'] = metrics['psnr_average_db'] >= 32 and metrics['psnr_y_db'] >= 35 and ssim >= .950
    (out / 'commands.json').write_text(json.dumps(commands, indent=2) + '\n')
    (out / 'metrics.json').write_text(json.dumps(metrics, indent=2) + '\n')
    print(json.dumps(metrics, indent=2))
    assert metrics['accepted'], metrics


if __name__ == '__main__':
    main()
