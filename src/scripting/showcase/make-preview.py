"""Create a contact sheet and animated preview from actual renderer PNGs (Pillow)."""
import argparse
import json
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    report = json.loads((output / "report.json").read_text(encoding="utf-8"))
    if report["failures"]:
        raise SystemExit("GPU checks failed; inspect checks.txt before making a preview")
    panels = [
        ("03_beauty.png", "LUA LIGHT GALLERY / PBR + DDGI + SHADOWS"),
        ("02_mid_animation.png", "SCRIPTED MOTION / ORBIT LIGHTS + KINETIC SCULPTURE"),
        ("04_gi_off.png", "FIXED POSE / DIRECT LIGHT ONLY"),
        ("05_gi_on.png", "FIXED POSE / DDGI ENABLED"),
        ("06_shadows_off.png", "FIXED POSE / SHADOWS DISABLED"),
        ("07_cluster_heatmap.png", "CLUSTERED LIGHT ASSIGNMENT"),
    ]
    width, height, caption = 640, 400, 38
    sheet = Image.new("RGB", (width * 2, (height + caption) * 3), (14, 18, 25))
    draw = ImageDraw.Draw(sheet)
    try:
        font = ImageFont.truetype("C:/Windows/Fonts/consola.ttf", 15)
    except OSError:
        font = ImageFont.load_default()
    for i, (filename, title) in enumerate(panels):
        x, y = (i % 2) * width, (i // 2) * (height + caption)
        with Image.open(output / filename) as image:
            sheet.paste(image.resize((width, height), Image.Resampling.LANCZOS), (x, y))
        draw.text((x + 12, y + height + 10), title, fill=(204, 220, 231), font=font)
    sheet.save(output / "contact-sheet.jpg", quality=93)
    filenames = sorted((output / "frames").glob("*.png"))
    expected = [f"{i:05}.png" for i in range(report["animation_frames"])]
    if [file.name for file in filenames] != expected:
        raise SystemExit("Frame sequence is incomplete or contains stale frames; use a new output directory")
    frames = []
    for index in range(len(filenames)):
        with Image.open(filenames[index]) as image:
            frames.append(image.resize((768, 480), Image.Resampling.LANCZOS).convert("RGB"))
    # Preserve every rendered frame; lossy per-frame recompression can make
    # slowly moving shadow boundaries and smooth gradients visibly breathe.
    durations = [round((i + 1) * 1000 / report["animation_fps"]) - round(i * 1000 / report["animation_fps"])
                 for i in range(len(frames))]
    frames[0].save(output / "showcase.webp", save_all=True, append_images=frames[1:],
                   duration=durations, loop=0, lossless=True, method=4)
    with Image.open(output / "showcase.webp") as preview:
        assert preview.n_frames == len(frames)
        assert preview.size == (768, 480)
    print(f"Preview: {output / 'showcase.webp'} ({len(frames)} frames); contact sheet: {output / 'contact-sheet.jpg'}")


if __name__ == "__main__":
    main()
