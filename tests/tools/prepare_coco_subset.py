#!/usr/bin/env python3
"""Build a deterministic YOLO-format evaluation subset from COCO val2017.

Usage (annotation JSON + val2017 images downloaded separately from the official
COCO site; this script does not download or redistribute data):

  python3 tests/tools/prepare_coco_subset.py \
      --images /tmp/coco/val2017 \
      --instances /tmp/coco/annotations/instances_val2017.json \
      --output /tmp/coco/eval-subset --count 500 --seed 42

  python3 tests/tools/prepare_coco_subset.py ... \
      --aspect-min 1.68 --aspect-max 1.88 --output /tmp/coco/eval-16x9

Only the six production model classes are exported (person, bicycle, car,
motorcycle, bus, truck) using the contiguous COCO detection ids expected by
D-FINE exports. Crowd annotations (iscrowd=1) are excluded because the
evaluator scores individual object boxes, not crowd regions.

Output layout:
  <output>/images/*.jpg
  <output>/labels/*.txt  (class cx cy width height, all normalized [0,1])
  <output>/metadata.json (source sha256, selection parameters, class counts)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import random
import shutil
import sys
from collections import Counter
from pathlib import Path

# COCO category id -> production model class id (0-based contiguous D-FINE map).
TARGET_CATEGORIES = {
    1: 0,   # person
    2: 1,   # bicycle
    3: 2,   # car
    4: 3,   # motorcycle
    6: 5,   # bus
    8: 7,   # truck
}
CLASS_NAMES = {
    0: "person",
    1: "bicycle",
    2: "car",
    3: "motorcycle",
    5: "bus",
    7: "truck",
}


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--images", required=True, type=Path, help="val2017 image directory")
    parser.add_argument("--instances", required=True, type=Path,
                        help="instances_val2017.json annotation file")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--count", type=int, default=500)
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--aspect-min", type=float, default=0.0,
                        help="minimum image width/height ratio (inclusive)")
    parser.add_argument("--aspect-max", type=float, default=1e9,
                        help="maximum image width/height ratio (inclusive)")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    if args.count < 1:
        print("--count must be positive", file=sys.stderr)
        return 2
    if not args.instances.is_file() or not args.images.is_dir():
        print("missing --images directory or --instances JSON file", file=sys.stderr)
        return 2
    with args.instances.open(encoding="utf-8") as handle:
        coco = json.load(handle)

    images = {entry["id"]: entry for entry in coco.get("images", [])}
    per_image: dict[int, list[dict]] = {}
    for annotation in coco.get("annotations", []):
        if annotation.get("iscrowd", 0) != 0:
            continue
        category_id = annotation.get("category_id")
        if category_id not in TARGET_CATEGORIES:
            continue
        bbox = annotation.get("bbox")
        if not isinstance(bbox, list) or len(bbox) != 4:
            continue
        x, y, width, height = (float(value) for value in bbox)
        if width <= 0.0 or height <= 0.0:
            continue
        per_image.setdefault(annotation["image_id"], []).append(annotation)

    candidates = []
    for image_id, annotations in per_image.items():
        image = images.get(image_id)
        if image is None:
            continue
        width = float(image["width"])
        height = float(image["height"])
        if width <= 0.0 or height <= 0.0:
            continue
        aspect = width / height
        if aspect < args.aspect_min or aspect > args.aspect_max:
            continue
        path = args.images / image["file_name"]
        if not path.is_file():
            continue
        candidates.append(image_id)
    candidates.sort()
    if not candidates:
        print("no candidate images matched the filters", file=sys.stderr)
        return 1
    rng = random.Random(args.seed)
    selected_ids = sorted(rng.sample(candidates, min(args.count, len(candidates))))

    output_images = args.output / "images"
    output_labels = args.output / "labels"
    if args.output.exists():
        shutil.rmtree(args.output)
    output_images.mkdir(parents=True)
    output_labels.mkdir(parents=True)

    referenced = 0
    exported_boxes = 0
    exported_by_class: Counter[str] = Counter()
    exported_by_size: Counter[str] = Counter()
    for image_id in selected_ids:
        image = images[image_id]
        width = float(image["width"])
        height = float(image["height"])
        lines = []
        for annotation in per_image[image_id]:
            x, y, box_w, box_h = (float(value) for value in annotation["bbox"])
            x1 = max(0.0, min(1.0, x / width))
            y1 = max(0.0, min(1.0, y / height))
            x2 = max(0.0, min(1.0, (x + box_w) / width))
            y2 = max(0.0, min(1.0, (y + box_h) / height))
            if x2 <= x1 or y2 <= y1:
                continue
            class_id = TARGET_CATEGORIES[annotation["category_id"]]
            cx = (x1 + x2) * 0.5
            cy = (y1 + y2) * 0.5
            lines.append(f"{class_id} {cx:.6f} {cy:.6f} {x2 - x1:.6f} {y2 - y1:.6f}")
            exported_boxes += 1
            exported_by_class[CLASS_NAMES[class_id]] += 1
            area = box_w * box_h
            if area < 32.0 * 32.0:
                exported_by_size["small"] += 1
            elif area < 96.0 * 96.0:
                exported_by_size["medium"] += 1
            else:
                exported_by_size["large"] += 1
        if not lines:
            continue
        source = args.images / image["file_name"]
        shutil.copyfile(source, output_images / source.name)
        (output_labels / (source.stem + ".txt")).write_text("\n".join(lines) + "\n",
                                                            encoding="utf-8")
        referenced += 1

    metadata = {
        "source_instances": str(args.instances),
        "source_instances_sha256": sha256_file(args.instances),
        "seed": args.seed,
        "requested_count": args.count,
        "candidate_images": len(candidates),
        "selected_images": referenced,
        "aspect_min": args.aspect_min,
        "aspect_max": args.aspect_max,
        "class_map": {str(key): value for key, value in TARGET_CATEGORIES.items()},
        "exported_boxes": exported_boxes,
        "exported_by_class": dict(sorted(exported_by_class.items())),
        "exported_by_size": dict(sorted(exported_by_size.items())),
        "notes": "COCO iscrowd annotations excluded; boxes normalized to selected image.",
    }
    (args.output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n",
                                               encoding="utf-8")
    print(json.dumps(metadata, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
