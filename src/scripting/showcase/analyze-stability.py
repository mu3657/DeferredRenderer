"""Measure temporal variation in the frozen-pose GPU capture (Pillow + NumPy)."""
import argparse
import json
from pathlib import Path
import numpy as np
from PIL import Image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    root = args.output.resolve()
    capture = json.loads((root / "stability.json").read_text())
    rois = {"wall": (300, 260, 500, 350), "floor": (740, 655, 850, 720),
            "sphere_edges": (390, 380, 800, 610), "shadow_edges": (590, 245, 925, 400)}
    results = {}
    for variant in capture["variants"]:
        name = variant["name"]
        files = sorted((root / name).glob("*.png"))
        if len(files) != capture["frames_per_variant"]:
            raise RuntimeError(f"incomplete {name} frame sequence")
        frames = np.stack([np.asarray(Image.open(file), dtype=np.float32) / 255 for file in files])
        result = {"history_used_gpu_frames": variant["history_used_gpu_frames"],
                  "history_miss_gpu_frames": variant["history_miss_gpu_frames"], "rois": {}}
        for label, (x0, y0, x1, y1) in rois.items():
            roi = frames[:, y0:y1, x0:x1, :]
            delta = np.abs(np.diff(roi, axis=0))
            deviation = np.std(roi, axis=0)
            result["rois"][label] = {"bounds_xyxy": [x0, y0, x1, y1],
                "adjacent_rgb_mae": float(delta.mean()), "adjacent_rgb_p99": float(np.quantile(delta, .99)),
                "temporal_std_mean": float(deviation.mean()), "temporal_std_p99": float(np.quantile(deviation, .99))}
        results[name] = result
    baseline = results["baseline"]["rois"]
    for name, variant in results.items():
        for label, roi in variant["rois"].items():
            roi["adjacent_mae_reduction_vs_baseline"] = 1 - roi["adjacent_rgb_mae"] / max(1e-12, baseline[label]["adjacent_rgb_mae"])
    (root / "temporal-metrics.json").write_text(json.dumps(results, indent=2))
    quality = {"finite_gpu_images": capture["all_finite"],
               "clock_and_cut_regressions": capture.get("failures", 0) == 0}
    if "offline_full_cycle" in results:
        fixed = results["offline_full_cycle"]
        quality["complete_cycle_has_no_history_misses"] = fixed["history_miss_gpu_frames"] == 0
        for label in ("sphere_edges", "shadow_edges"):
            quality[label + "_variation_reduced_at_least_75_percent"] = fixed["rois"][label]["adjacent_mae_reduction_vs_baseline"] >= .75
    (root / "temporal-quality-checks.json").write_text(json.dumps(quality, indent=2))
    print(json.dumps(results, indent=2))
    if not all(quality.values()):
        raise SystemExit("temporal quality regression: inspect temporal-quality-checks.json")


if __name__ == "__main__":
    main()
