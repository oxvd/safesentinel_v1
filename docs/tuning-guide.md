# Safe Sentinel Tuning Guide

Start with the defaults for the pilot and tune from reviewed events and
feedback. Every change is validated and applied atomically; keep notes in the
config history.

## Pipeline cadence and CPU

- `runtime.analysis_fps` (example/demo now 6, max 6) drives motion gate,
  inference, tracking and rules. 6 FPS keeps per-step person movement under
  the tracker's 0.30 IoU gate on moving subjects (see demo docs
  `CORRECT-PERCEPTION-2027-01-02.md`). Lower it to 3, then 2, for 8+ cameras on
  a low-power N100 if inference queue depth grows or CPU stays above ~70%;
  validation warns if the effective keep-alive cadence can no longer satisfy
  `tracker.confirm_window_seconds` or `max_lost_seconds`.
- `runtime.evidence_fps` (example/demo 12, max 30; match the camera's native FPS
  for smooth clips) controls ring-buffer frames used for evidence clips;
  lowering it reduces JPEG encode and disk load. The demo uses 12 FPS (native
  12 FPS source) for smooth 12 FPS H.264 clips; ring RAM is ~1.9 MB at 768x432.
- Live dashboard video is clean MJPEG at up to 20 FPS only while a dashboard
  viewer is connected; detection/overlay boxes still update at `analysis_fps`.
  The browser receives all cameras on one multiplexed connection
  (`/api/live/stream.mjpg`) and draws boxes/zones from `/api/cameras/:id/live/overlay`.
- Keep `motion_gate.enabled: true` and scope it to active zones. The gate
  suppresses static scenes and lighting changes; heartbeat detection keeps
  idle scenes covered.
- Per-camera `runtime_overrides` can lower FPS or worker counts for busy
  cameras. `inference.workers` per model is shared by cameras using that model.
- Use **System & Backup -> Metrics** to inspect `detect_latency_ms`,
  `queue_depth`, `frames_dropped`, `gate_skips`, `detector_runs` and RSS/CPU.

## Detection thresholds

- `inference.confidence_threshold`, `min_box_width_norm`,
  `min_box_height_norm` and `min_box_area_norm` support `default` and
  per-class values (all normalized to the original analysis frame). The shipped
  example/demo use 0.45 confidence and conservative sliver guards (height 0.015
  default / 0.02 person; area 0.0003 default / 0.0005 person; person width
  0.012). On 400 held-out COCO val2017 images (1,805 labeled boxes) this cut
  false boxes/image 56.5% and raised F1 8.6 pp versus letterbox/0.35, at a cost
  of 4.4 pp recall (7.6 pp on small objects). If distant small-person recall
  matters more, lower the threshold/drop the area guard after checking your own
  labeled frames; do not tune blindly. Raise thresholds for night/IR false
  boxes only with reviewed evidence.
- `models.<id>.resize_mode` defaults to `stretch` for D-FINE (its training/eval
  transform) and `letterbox` for YOLO/generic families; explicit config wins.
  On held-out COCO val2017 stretch improved AP@0.5 by 2.9 pp and recall by
  1.7 pp at a fixed threshold over letterbox.
- Check `analysis_width`/`analysis_height` in camera stream settings: match the
  camera/source resolution (demo source is 768x432; 1280x720 is a common
  sub-stream for 1080p cameras). Do not upscale a small source.
- Benchmark detector changes with `sentinel-perception-eval` on a labeled
  YOLO-format set (see `tests/tools/perception_eval.cpp` and
  `tests/tools/prepare_coco_subset.py`); raw unlabeled detection counts are not
  accuracy evidence.
- **Privacy masks:** draw them before zones; `exclude_from_analysis` prevents
  detection in neighbor/private areas, `exclude_from_evidence` blacks them out
  in snapshots/clips.

## Rules

- Templates provide safe defaults. Common tuning levers:
  - `zone_presence` / `loitering` / `stationary`: `min_dwell_seconds`; anchor is
    the bottom-center of the box, so draw zone edges with a small margin.
  - `wrong_direction`: zone/rule direction arrow, `tolerance_deg`,
    `min_speed_norm`, `min_track_age_seconds`.
  - `proximity`: `max_distance_norm` (or `max_distance_world_m` with a
    homography), `paired_classes`, `vehicle_min_speed_norm`.
  - `crowding`: `max_count`, `min_dwell_seconds`.
  - `line_crossing`: line endpoints, `direction` (`any`, `a_to_b`, `b_to_a`).
  - `baseline_anomaly`: `metric` (`count|dwell|speed|any`), `z_threshold` and
    `min_absolute_delta` override the global defaults; `min_score` gates the
    mapped sub-score.
- Persistence (`min_hits`, `window_seconds`, `release_seconds`) suppresses
  1-frame spikes; cooldown scopes `zone|subject|rule` prevent spam. Validation
  warns when persistence is under-sampled for the analysis FPS.
- Schedules are site-timezone aware (overnight windows, weekdays, excluded
  dates, site holidays). Use them to scope after-hours rules instead of
  duplicating rules.
- Use `use_baseline: true` on deterministic rules to add the 0.2-weight
  statistical sub-score for prioritization; deterministic rules still fire on
  condition + persistence.

## Statistical baseline

- Defaults: 7-day warm-up, 1-minute buckets, min 12 samples/hour-of-week bucket,
  `z_threshold` 3.5, sigma floor `max(0.5, 10% of mean)`, EWMA alpha 0.05.
- Warm-up is per profile (camera/zone/class): both `warmup_days` and
  `min_samples_per_bucket` must be satisfied. Site holidays are excluded.
- Changing a zone polygon or the classes rules target changes `zone_hash` and
  cold-starts that profile. Use **Baseline -> Reset zone/all** after major site
  changes and after holiday seasons that altered traffic patterns.
- Check **Baseline** coverage after a week: profiles should show `warmed` with
  ~168 warmed buckets; partial coverage usually means camera downtime or
  profiles with no data during some hours.
- Count `0->1` spikes are suppressed by the count delta guard (`>=1`); dwell
  needs >=15 s delta; speed needs >=0.01 normalized delta.
- Drift adapts daily at/after 03:00 site-local time from the last 7 days of
  windows (mean EWMA alpha; variance bounded ±20% per adaptation).

## Homography / metric rules

- Provide >= 4 ground-plane correspondences per camera (`homography
  image_points/world_points`). Image points must be normalized `[0,1]`; world
  points are meters; degenerate/collinear sets or fits with RMS reprojection
  error > 1.0 m are rejected at validation.
- With a homography, `stationary.max_speed_world_mps` (default 1.0) is used;
  `loitering.max_radius_world` and `proximity.max_distance_world_m` apply when
  configured (otherwise normalized thresholds remain).

## Alert noise and sensitivity

- `max_alerts_per_hour` on rules/bindings suppresses notification floods (events
  are still stored, outbox shows `suppressed`).
- Quiet hours schedules suppress non-critical alerts at event start time.
- `min_severity` per channel filters delivery; `notify_on_close` and
  `send_clip_followup` control follow-ups.
- Review feedback verdicts weekly: false-positive clusters usually point to a
  zone boundary, class threshold, schedule, or baseline warm-up issue.

## Tuning workflow

1. Run log-only (channels configured but notifications quiet/disabled) for 7
   days to warm the baseline and collect event stats.
2. Review events with the site security team daily; record tuning decisions in
   config apply notes.
3. Enable channels; revisit after 24–48 h.
4. After any major layout/camera change, update zones/homography, validate,
   apply and reset affected baseline profiles.
