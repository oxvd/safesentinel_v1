#!/usr/bin/env python3
"""Constrained multi-camera capacity lab (Docker proxy, NOT target-hardware proof).

Generates a valid multi-camera site config from configs/sentinel.example.json,
runs the Docker demo image under an explicit CPU/RAM quota with N looped local
video streams, samples docker stats and /api/metrics, and writes a JSON report.

Usage:
  python3 scripts/capacity_lab.py --cameras 8 --cpus 2 --analysis-fps 3 \
      --evidence-fps 5 --seconds 25 --out capacity-8cam-2cpu-3fps.json

The report must be labeled as a proxy envelope. It does not prove performance on
the target mini-PC or with real RTSP cameras.
"""
from __future__ import annotations

import argparse
import http.cookiejar
import json
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path


def docker_bin() -> str:
    found = shutil.which("docker")
    if found:
        return found
    mac = Path("/Applications/Docker.app/Contents/Resources/bin/docker")
    if mac.exists():
        return str(mac)
    raise SystemExit("docker CLI not found")


def run(cmd: list[str], check: bool = True, timeout: float | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, text=True, capture_output=True, check=check, timeout=timeout)


def http_json(url: str, payload: dict | None = None, opener=None) -> tuple[int, dict]:
    data = None
    headers = {}
    if payload is not None:
        data = json.dumps(payload).encode("utf-8")
        headers["Content-Type"] = "application/json"
    request = urllib.request.Request(url, data=data, headers=headers)
    try:
        with (opener.open(request, timeout=5) if opener else urllib.request.urlopen(request, timeout=5)) as response:
            body = response.read().decode("utf-8")
            return response.status, json.loads(body) if body else {}
    except urllib.error.HTTPError as error:
        body = error.read().decode("utf-8", errors="replace")
        try:
            parsed = json.loads(body) if body else {}
        except json.JSONDecodeError:
            parsed = {"raw": body}
        return error.code, parsed


def build_config(template: dict, cameras: int, analysis_fps: float, evidence_fps: float,
                 container_video: str) -> dict:
    config = json.loads(json.dumps(template))
    config["runtime"]["analysis_fps"] = analysis_fps
    config["runtime"]["evidence_fps"] = evidence_fps
    config["models"]["dfine_nano_coco_v1"]["path"] = "/opt/safe-sentinel/models/dfine_nano.onnx"
    base_camera = config["cameras"][0]
    generated = []
    for index in range(1, cameras + 1):
        camera = json.loads(json.dumps(base_camera))
        camera_id = f"cap_cam_{index:02d}"
        camera["id"] = camera_id
        camera["name"] = f"Capacity camera {index:02d}"
        camera["enabled"] = True
        camera.pop("runtime_overrides", None)
        camera["stream"] = {
            "url": container_video,
            "transport": "tcp",
            "analysis_width": 768,
            "analysis_height": 432,
            "stall_timeout_seconds": 8,
            "reconnect_backoff_seconds": [1, 2, 5, 10, 30],
        }
        camera["privacy_masks"] = []
        camera["zones"] = [{
            "id": "full_frame",
            "name": "Full frame",
            "polygon": [[0.0, 0.0], [1.0, 0.0], [1.0, 1.0], [0.0, 1.0]],
            "color": "#ff4d4d",
            "severity_hint": "medium",
        }]
        camera["rules"] = [{
            "id": f"r_{camera_id}_person",
            "name": f"Person anywhere ({camera_id})",
            "type": "zone_presence",
            "enabled": True,
            "severity": "medium",
            "zones": ["full_frame"],
            "target_classes": ["person"],
            "schedule": "always",
            "params": {"min_dwell_seconds": 0.5, "min_confidence": 0.45},
            "persistence": {"min_hits": 2, "window_seconds": 2.0, "release_seconds": 1.5},
            "cooldown": {"seconds": 30, "scope": "zone"},
            "notify": [],
        }]
        generated.append(camera)
    config["cameras"] = generated
    return config


def metric_sum(counters: dict, prefix: str) -> float:
    return sum(float(value) for key, value in counters.items() if key.startswith(prefix))


def percentile_hist(histograms: dict, key: str) -> dict:
    entry = histograms.get(key, {})
    return {field: entry.get(field) for field in ("count", "p50", "p95", "p99", "max")}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", default="safe-sentinel:demo")
    parser.add_argument("--cameras", type=int, default=8)
    parser.add_argument("--cpus", default="2")
    parser.add_argument("--memory", default="2g")
    parser.add_argument("--analysis-fps", type=float, default=3.0)
    parser.add_argument("--evidence-fps", type=float, default=5.0)
    parser.add_argument("--warmup", type=float, default=12.0)
    parser.add_argument("--seconds", type=float, default=25.0)
    parser.add_argument("--port", type=int, default=8095)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--video-host", type=Path, default=None)
    parser.add_argument("--model-host", type=Path, default=None)
    args = parser.parse_args()
    if args.cameras < 1 or args.warmup < 0 or args.seconds <= 0:
        parser.error("cameras must be >= 1, warmup >= 0, seconds > 0")
    script_root = Path(__file__).resolve().parent.parent
    demo_root = script_root.parent
    video = args.video_host or (demo_root / "media" / "people-detection.mp4")
    model = args.model_host or (script_root / "models" / "dfine_nano.onnx")
    template_path = script_root / "configs" / "sentinel.example.json"
    for label, path in (("video", video), ("model", model), ("template", template_path)):
        if not path.is_file():
            print(f"missing {label}: {path}", file=sys.stderr)
            return 2
    docker = docker_bin()
    container = f"safe-sentinel-capacity-{args.port}"
    temp_root = Path(tempfile.mkdtemp(prefix="ss-capacity-"))
    data_dir = temp_root / "data"
    config_dir = temp_root / "config"
    media_dir = temp_root / "media"
    data_dir.mkdir()
    config_dir.mkdir()
    media_dir.mkdir()
    container_video = "/media/" + video.name
    shutil.copyfile(video, media_dir / video.name)
    config = build_config(json.loads(template_path.read_text()), args.cameras,
                          args.analysis_fps, args.evidence_fps, container_video)
    config_file = config_dir / "sentinel.json"
    config_file.write_text(json.dumps(config, indent=2) + "\n")

    report = {
        "kind": "docker_proxy_not_target_hardware",
        "image": args.image,
        "cameras": args.cameras,
        "cpu_quota": args.cpus,
        "memory_quota": args.memory,
        "analysis_fps": args.analysis_fps,
        "evidence_fps": args.evidence_fps,
        "inference_workers_per_model": 2,
        "video": video.name,
        "warmup_seconds": args.warmup,
        "measure_seconds": args.seconds,
        "ok": False,
    }
    try:
        run([docker, "rm", "-f", container], check=False)
        launch = [
            docker, "run", "-d", "--name", container,
            "--cpus", str(args.cpus), "--memory", str(args.memory),
            "-p", f"{args.port}:8080",
            "-v", f"{data_dir}:/data",
            "-v", f"{config_dir}:/etc/safe-sentinel",
            "-v", f"{media_dir}:/media:ro",
            "-v", f"{model}:/opt/safe-sentinel/models/dfine_nano.onnx:ro",
            "-e", f"SAFE_SENTINEL_CAM_YARD_04_URL={container_video}",
            "-e", "SAFE_SENTINEL_SETUP_TOKEN=capacity-lab-token",
            args.image,
        ]
        launched = run(launch)
        if launched.returncode != 0:
            raise RuntimeError(launched.stderr.strip())
        base = f"http://127.0.0.1:{args.port}"
        deadline = time.time() + 60
        while time.time() < deadline:
            try:
                status, _ = http_json(base + "/api/health")
                if status == 200:
                    break
            except Exception:
                pass
            time.sleep(1)
        else:
            raise RuntimeError("container did not become healthy")
        status, setup = http_json(base + "/api/setup",
                                  {"token": "capacity-lab-token", "username": "admin",
                                   "password": "SafeSentinel2026"})
        if status not in (200, 201) or not setup.get("ok"):
            raise RuntimeError(f"setup failed: {status} {setup}")
        jar = http.cookiejar.CookieJar()
        opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(jar))
        login_status, login = http_json(base + "/api/auth/login",
                                        {"username": "admin", "password": "SafeSentinel2026"},
                                        opener)
        if login_status != 200:
            raise RuntimeError(f"login failed: {login_status} {login}")
        time.sleep(args.warmup)
        samples = []
        queue_depths = []
        def sample_stats():
            stats = run([docker, "stats", "--no-stream", "--format",
                         "{{.CPUPerc}}|{{.MemUsage}}", container]).stdout.strip()
            cpu_text, mem_text = stats.split("|", 1)
            memory_mib = float(mem_text.split("MiB")[0].strip()) if "MiB" in mem_text else None
            return {"cpu_percent": float(cpu_text.rstrip("%")), "memory_mib": memory_mib}
        end_time = time.time() + args.seconds
        metrics_response = {}
        while time.time() < end_time:
            samples.append(sample_stats())
            try:
                _, sampled_metrics = http_json(base + "/api/metrics", opener=opener)
                metrics_response = sampled_metrics
                depth = sampled_metrics.get("metrics", {}).get("gauges", {}).get("queue_depth")
                if depth is not None:
                    queue_depths.append(float(depth))
            except Exception:
                pass
            time.sleep(min(5.0, max(0.0, end_time - time.time())))
        _, metrics_response = http_json(base + "/api/metrics", opener=opener)
        metrics = metrics_response.get("metrics", {})
        counters = metrics.get("counters", {})
        gauges = metrics.get("gauges", {})
        histograms = metrics.get("histograms", {})
        detect = percentile_hist(histograms, "detect_latency_ms")
        clip = percentile_hist(histograms, "evidence_clip_assembly_ms")
        cpu_values = [s["cpu_percent"] for s in samples]
        report.update({
            "ok": True,
            "uptime_s": metrics_response.get("uptime_s"),
            "cpu_samples_percent": cpu_values,
            "cpu_mean_percent": round(sum(cpu_values) / len(cpu_values), 2) if cpu_values else None,
            "cpu_max_percent": max(cpu_values) if cpu_values else None,
            "rss_mib_samples": [s["memory_mib"] for s in samples],
            "rss_mib_max": max((s["memory_mib"] or 0.0) for s in samples) if samples else None,
            "detect_latency_ms": detect,
            "target_detector_fps": args.cameras * args.analysis_fps,
            "detect_rate_fps_observed": round(detect.get("count", 0) / metrics_response.get("uptime_s", 1.0), 3)
            if metrics_response.get("uptime_s") else None,
            "detector_completion_ratio": round(
                (detect.get("count", 0) / metrics_response.get("uptime_s", 1.0)) /
                (args.cameras * args.analysis_fps), 3)
            if metrics_response.get("uptime_s") and args.cameras * args.analysis_fps > 0 else None,
            "queue_depth": gauges.get("queue_depth"),
            "queue_depth_samples": queue_depths,
            "queue_depth_max": max(queue_depths) if queue_depths else None,
            "frames_dropped": metric_sum(counters, "frames_dropped"),
            "pipeline_frames_analyzed": metric_sum(counters, "pipeline_frames_analyzed_total"),
            "pipeline_detector_runs": metric_sum(counters, "pipeline_detector_runs_total"),
            "pipeline_gate_skips": metric_sum(counters, "pipeline_gate_skips_total"),
            "events_confirmed": metric_sum(counters, "events_confirmed_total"),
            "evidence_frames_encoded": metric_sum(counters, "evidence_frames_encoded"),
            "evidence_frames_dropped": metric_sum(counters, "evidence_frames_dropped"),
            "evidence_clips_created": counters.get("evidence_clips_created"),
            "evidence_clip_assembly_ms": clip,
            "active_tracks": metric_sum(gauges, "tracks_active"),
            "counters": counters,
            "gauges": gauges,
            "config_version": None,
        })
        _, config_response = http_json(base + "/api/config", opener=opener)
        report["config_version"] = config_response.get("config_version")
        report["ok"] = True
        print(json.dumps(report, indent=2))
        if args.out:
            args.out.write_text(json.dumps(report, indent=2) + "\n")
        return 0
    except Exception as error:
        report["error"] = str(error)
        try:
            logs = run([docker, "logs", "--tail", "40", container], check=False)
            report["logs_tail"] = (logs.stdout + logs.stderr)[-4000:]
        except Exception:
            pass
        print(json.dumps(report, indent=2), file=sys.stderr)
        if args.out:
            args.out.write_text(json.dumps(report, indent=2) + "\n")
        return 1
    finally:
        run([docker, "rm", "-f", container], check=False)
        shutil.rmtree(temp_root, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
