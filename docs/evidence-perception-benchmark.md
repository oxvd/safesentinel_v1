# Perception Benchmark Evidence (2027-01-02)

**Scope:** Build item 1 *Correct perception*. Measurements below are on held-out
COCO val2017 images with human labels, using the production C++
`DetectorModel`/`OnnxRuntimeBackend` preprocessing and decode path. They are
general-purpose detector evidence, **not** customer-camera or night/IR accuracy.

## Dataset and provenance

- COCO val2017 held-out subset, deterministic sample of 400 images from 2,968
  val images containing at least one of the 6 production classes (seed 42).
- 1,805 labeled boxes: person 1,335; bicycle 66; car 263; motorcycle 52;
  bus 32; truck 57. Size: small 607; medium 622; large 576. `iscrowd`
  annotations excluded.
- `instances_val2017.json` SHA-256:
  `e8c7f7908f1d7278341fae127d0da654f102f11bd7b21d8aeefa635b8c810b6f`
  (obtained from the HuggingFace `merve/coco` mirror after official
  `images.cocodataset.org` single-stream download measured ~200 KB/s).
- Converted to YOLO format with `tests/tools/prepare_coco_subset.py`.
- Model: `models/dfine_nano.onnx` SHA-256
  `13ef4751802907ccd531d2f07c4cfd5792b4136ef79e868f676f948d7a08936d`
  (D-FINE Nano, Apache-2.0, 15.56 MB, 640x640 input).
- CPU ONNX Runtime 2 intra-op / 1 inter-op threads in the shared 16-core
  Docker builder VM; latency is indicative only (target mini-PC unavailable).

## Harness

`src/vision/perception_metrics.{hpp,cpp}` + `tests/tools/perception_eval.cpp`
(binary `sentinel-perception-eval`, manual, not shipped):
AP@0.5 / AP@0.5:0.95, global and per-class operating points and threshold
sweeps, false boxes/image, empty-image false positives, subset recall
(small/medium/large pixel area, edge-touching, overlapping same-class GT),
latency percentiles, optional per-image detection dump for offline sweeps.
Active unit tests: `vision_perception_metrics_test` (11 cases).

Reproduction (builder container, dataset prepared under `/tmp/perception/val400`):

```sh
sentinel-perception-eval \
  --images /tmp/perception/val400/images \
  --labels /tmp/perception/val400/labels \
  --model /src/models/dfine_nano.onnx \
  --sha256 13ef4751802907ccd531d2f07c4cfd5792b4136ef79e868f676f948d7a08936d \
  --resize-mode stretch --confidence-floor 0.01 --operating-threshold 0.45 \
  --min-box-width default=0,person=0.012 \
  --min-box-height default=0.015,person=0.02 \
  --min-box-area default=0.0003,person=0.0005 \
  --json-out result.json
```

## Before -> after (same 400 images / 1,805 boxes)

Before: `letterbox`, confidence 0.35 (car/truck 0.40), person min width 0.012,
no height/area filter; evaluation at 0.35.
After: `stretch`, confidence 0.45 all four classes, person min width 0.012,
height 0.015 default / 0.02 person, area 0.0003 default / 0.0005 person;
evaluation at 0.45.

| Metric | Before | After | Delta |
|---|---:|---:|---:|
| AP@0.5 (macro) | 0.6794 | 0.7059 | +2.65 pp |
| AP@0.5:0.95 | 0.4753 | 0.5037 | +2.84 pp |
| Precision | 0.5239 | 0.7042 | +18.0 pp |
| Recall | 0.7335 | 0.6898 | -4.4 pp |
| F1 | 0.6113 | 0.6969 | +8.6 pp |
| False boxes / image | 3.007 | 1.308 | -56.5% |
| TP / FP / FN | 1324 / 1203 / 481 | 1245 / 523 / 560 | FP -680 |
| Small-object recall | 0.443 | 0.367 | -7.6 pp |
| Medium recall | 0.820 | 0.793 | -2.7 pp |
| Large recall | 0.946 | 0.918 | -2.8 pp |
| Edge-touching recall | 0.892 | 0.830 | -6.2 pp |
| Overlapping-GT recall | 0.775 | 0.698 | -7.7 pp |
| Person AP@0.5 / P / R | 0.742 / 0.562 / 0.753 | 0.746 / 0.726 / 0.702 | AP +0.4, P +16.4, R -5.1 pp |

Per-class AP@0.5 after: person 0.746, bicycle 0.559, car 0.632, motorcycle
0.751, bus 0.908, truck 0.639.

## Preprocessing A/B at fixed threshold 0.35 (no size filters)

| Mode | AP@0.5 | AP@0.5:0.95 | Recall | Precision | Mean latency* | p95 latency* |
|---|---:|---:|---:|---:|---:|---:|
| letterbox | 0.6796 | 0.4755 | 0.7368 | 0.5220 | 96.9 ms | 124.8 ms |
| stretch | 0.7082 | 0.5044 | 0.7535 | 0.5069 | 101.1 ms | 131.0 ms |

\* Single-process, shared builder VM (not target hardware). Stretch improves
AP@0.5 and recall for every class, at slightly more low-confidence false
positives. D-FINE's training/eval transform resizes directly to the square
input, so `resize_mode` now defaults to `stretch` for the D-FINE family
(`letterbox` default for YOLO/generic; explicit config still wins).

## Threshold and size-filter calibration (stretch)

Threshold sweep (no size filters): 0.35 P 0.507 / R 0.753 / F1 0.606;
**0.45 P 0.703 / R 0.695 / F1 0.699**; 0.55 P 0.825 / R 0.618 / F1 0.707;
0.65 P 0.909 / R 0.539 / F1 0.677. 0.45 chosen to retain recall (person recall
0.708 vs 0.643 at 0.55). The tracker's new-track gate is already 0.50, so
detections below 0.50 only aid low-score association.

Size filters at 0.45: none F1 0.699 / small recall 0.382; shipped guard
F1 0.697 / small recall 0.367; aggressive person w0.02/h0.04/area0.0012
F1 0.687 / small recall 0.290 (rejected). Filters are sliver guards only.

## Sampling / tracking regression

Synthetic tracker unit test `SixFpsKeepsIdOnFastPersonWhereThreeFpsFragments`
(0.1467 widths/s, 8%-wide box, default 0.30 IoU gate): 3 FPS produces 0
confirmed tracks over 4 s; 6 FPS produces 1 stable confirmed ID. Example and
demo configs moved from 3 to 6 analysis FPS; evidence FPS 12.

## Acceptance gates / blockers

The diagnosis gates (precision/recall >= 0.95, mAP@0.5 >= 0.90) are **not met**
on held-out COCO val2017 (0.704 / 0.690, mAP@0.5 0.706). Real validations are
blocked on human labels for the demo/customer camera domain, night/IR/ROI
footage, and target mini-PC 8-10 stream hardware. Do not present COCO numbers
as customer-camera accuracy; next step is labeled domain evaluation before
model-tier/fine-tune decisions.

Live demo single-camera measurements (fresh-data throwaway containers, same
`0db905c` image, 50 s warm-up, 3 CPU samples 5 s apart): at **3 FPS** CPU
samples 179.1% (startup/event spike), 86.4%, 97.2%; RSS 184.4 MiB; detect p50
102.4 / p95 150.4 / p99 159.1 ms; 203 samples / 68.8 s = 2.95 FPS; queue 0;
5 events; clip assembly p50 744 ms. At **6 FPS** CPU 170.9%, 167.2%, 169.9%;
RSS 182.5-183.0 MiB; detect p50 97.6 / p95 128.4 / p99 137.7 ms; 443 samples /
75.0 s = 5.91 FPS; queue 0; 5 events; clip assembly p50 728 ms. 6 FPS nearly
doubles CPU/throughput with flat RSS/clip latency and lower p95/p99 on this
16-core Docker Desktop VM; target mini-PC 8-10 stream validation is blocked.


## Synthetic qualification and proxy capacity (2027-01-02 follow-up)

- Added deterministic synthetic oracle suite (`perception_synthetic_test`):
  exact 6 FPS crossing event timing (confirmed at 667 ms, confirmation delay
  333 ms, 1 ID), dropout fragmentation (36 frames, 7 gaps -> fragmentations 7,
  ID switches 0, recall 0.75, MOTA 0.75, IDF1 0.857), 2-frame false-positive +
  low-score noise rejection (0 confirmed tracks/events), overlapping people
  (0 ID switches), and rendered labeled-scene subset/oracle metrics.
- Fixed two bugs found by the synthetic/capacity work:
  1. Low-score detections can no longer confirm tentative tracks (ByteTrack
     recovery only applies to confirmed/lost tracks) — prevents weak noise
     confirming a single high-score false positive.
  2. Multi-camera startup now reuses a staged same-model `InferenceService`
     instead of creating a duplicate/dangling service pointer for camera 2+.
- Added deterministic image degradation presets (`dark`, `lowlight`, `ir`,
  `blur`, `noise`, `jpeg30`, `occlude`, `downscale`) and
  `sentinel-perception-eval --degrade` for labeled degradation curves.
- Added tracking/event metrics library + `sentinel-sequence-eval` CLI:
  MOTA/MOTP/IDF1/ID switches/fragmentations/false tracks/confirmation delay and
  event P/R/F1/duplicates/start+duration errors (ready for labels).
- Added `scripts/capacity_lab.py` constrained Docker proxy. 8 busy demo streams
  with shared `workers: 2`: 4 vCPU @ 3 FPS completed only 36.3% of detection
  runs (p95 305 ms, queue max 6); 4 vCPU @ 1 FPS completed 96.3% but confirmed
  0 events (low-FPS tracking fragmentation); 8 vCPU @ 3 FPS still 36.4%
  (worker-pool capped ~8.7 det/s). Target mini-PC capacity remains unproven;
  example runtime base is now 3 FPS/5 FPS evidence with a single-camera 6/12
  override and a validation warning for >=6 enabled cameras above 1 FPS.
