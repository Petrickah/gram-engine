#!/usr/bin/env python3
"""Graphs benchmark recordings (the Profiler panel's Record button, docs/wave-2-benchmarking.md).

    python3 tools/plot_benchmark.py build/gram-engine/macos/release/benchmarks/2026-11-25_15-50-57.csv
    python3 tools/plot_benchmark.py build/gram-engine/macos/release/benchmarks/          # every .csv in it
    python3 tools/plot_benchmark.py a.csv b.csv --output comparison.png --show

For each recording, a graph saved next to its .csv (<name>.png): the passes' GPU ms stacked (the band's top is
the GPU's whole frame) and the FPS, against time. Given more than one recording (several files, or a folder),
also a comparison: every recording's FPS on the same axes, and one horizontal stacked bar per recording with
each pass's mean ms, in the order given. Each recording is labelled by its *Note* when every recording has a
different one (prefixed with the GPU when the GPUs differ), else by the settings that differ between the
recordings (from the .json next to each .csv); what they share goes into the title. Recordings made *Until a
sample count* are plotted against samples rather than seconds, so runs of different speeds line up. Saved as
comparison.png in the first recording's folder, unless --output says otherwise.

Needs matplotlib: `python3 -m pip install matplotlib`.
"""

import argparse
import csv
import json
import sys
import textwrap
from pathlib import Path

# Keys that say how a run was made but never tell two runs apart usefully in a label.
# The trees' stats too: they follow from the scene and the strategy, and a node more or less is no difference to show.
IGNORED_IN_LABELS = {"driver_info", "bvh_tree", "bvh_sphere_tree", "bvh_triangle_tree"}

# Categorical colors in a fixed order (eight slots, checked for color-blind separation): pass i, or recording i,
# always gets slot i, so a pass has the same color in every graph.
COLORS = ["#257de0", "#f47230", "#00b894", "#f2a600", "#ee7fac", "#008a17", "#6a4ce2", "#ec4647"]


def color(i: int) -> str:
    return COLORS[i % len(COLORS)]


class Recording:
    def __init__(self, path: Path, skip: int):
        self.path = path
        with path.open(newline="") as f:
            every_row = list(csv.DictReader(f))
        rows = every_row[skip:]
        if not rows:
            sys.exit(f"{path}: no rows left (stopped before its first interval, or --skip too large)")

        def column(name):
            return [float(row[name]) if row[name] else None for row in rows]

        self.time = column("time_s")
        self.fps = column("fps")
        self.frame_ms = column("frame_ms")
        # The passes, in the order they ran: every "<name> ms" column but the frame's own.
        self.passes = {name[:-3]: column(name) for name in rows[0] if name.endswith(" ms")}

        settings_path = path.with_suffix(".json")
        self.settings = json.loads(settings_path.read_text()) if settings_path.exists() else {}

        # The samples per pixel accumulated when each row's interval started: every interval's frames (its FPS
        # times its length; the last one's length taken as the one before it) times the samples per frame.
        # Counted from the first row, so a skipped warm-up row still counts its frames.
        per_frame = float(self.settings.get("samples_per_frame") or 1)
        times = [float(row["time_s"]) for row in every_row]
        lengths = [b - a for a, b in zip(times, times[1:])]
        lengths.append(lengths[-1] if lengths else 0.0)
        samples, total = [], 0.0
        for row, length in zip(every_row, lengths):
            samples.append(total)
            total += float(row["fps"] or 0) * length * per_frame
        self.samples = samples[skip:]

    def until_samples(self) -> bool:
        """Recorded *Until a sample count* (the .json's recording: "4096 samples")."""
        return self.settings.get("recording", "").endswith(" samples")

    def mean(self, values):
        measured = [v for v in values if v is not None]
        return sum(measured) / len(measured) if measured else 0.0


def zeros_for_missing(values):
    """A stack needs a number everywhere: a pass not measured in an interval adds nothing to it."""
    return [v if v is not None else 0.0 for v in values]


def describe(settings: dict, keys) -> str:
    # The note as it was written; every other setting as "<key> <value>".
    return ", ".join(settings[key] if key == "note" else f"{key.replace('_', ' ')} {settings[key]}" for key in keys if key in settings)


def short_gpu(name: str) -> str:
    for prefix in ("NVIDIA GeForce ", "AMD Radeon ", "Apple "):
        name = name.removeprefix(prefix)
    return name


def labels_for(recordings, differing):
    """Each recording's label, and whether it is its note (then the note isn't a setting for the title)."""
    notes = [r.settings.get("note", "").strip() for r in recordings]
    if all(notes) and len(set(notes)) == len(notes):
        gpus = [r.settings.get("gpu", "") for r in recordings]
        if len(set(gpus)) > 1:
            return [f"{short_gpu(gpu)}: {note}" for gpu, note in zip(gpus, notes)], True
        return notes, True

    labels = [describe(r.settings, differing) for r in recordings]
    # Recordings whose settings are the same (a code change, a panel moved: nothing the .json knows) would get the
    # same label, or none: the recording's time tells them apart.
    stamped = []
    for r, label in zip(recordings, labels):
        stamp = r.path.stem[-8:].replace("-", ":")
        stamped.append(stamp if not label else f"{label} ({stamp})" if labels.count(label) > 1 else label)
    return stamped, False


def title(text: str) -> str:
    """Long settings lists wrapped instead of running off the image."""
    return textwrap.fill(text, width=150)


def fps_axis_from_zero(axis, recordings):
    """0 at the bottom, a tenth of headroom at the top so the highest line isn't drawn on the frame."""
    highest = max(v for r in recordings for v in r.fps if v is not None)
    axis.set_ylim(0, highest * 1.1)


def plot_one(recording: Recording, zero: bool, plt):
    figure, (passes_axis, fps_axis) = plt.subplots(2, 1, sharex=True, figsize=(11, 8), layout="constrained")

    names = list(recording.passes)
    passes_axis.stackplot(recording.time, *[zeros_for_missing(recording.passes[n]) for n in names], labels=names,
                          colors=[color(i) for i in range(len(names))])
    passes_axis.plot(recording.time, recording.frame_ms, "k--", linewidth=1, label="whole frame (CPU + GPU + waiting)")
    passes_axis.set_ylabel("ms per frame (mean per interval)")
    passes_axis.legend(fontsize="small", loc="lower right")
    passes_axis.grid(True, alpha=0.3)

    fps_axis.plot(recording.time, recording.fps, color=color(0), linewidth=2)
    fps_axis.set_ylabel("FPS (frames / interval)")
    fps_axis.set_xlabel("time (s)")
    fps_axis.grid(True, alpha=0.3)
    if zero:
        fps_axis_from_zero(fps_axis, [recording])

    keys = ("note", "gpu", "driver", "configuration", "resolution", "vsync", "render_scale", "fsr", "samples_per_frame", "max_bounces", "bvh")
    figure.suptitle(f"{recording.path.stem}\n{title(describe(recording.settings, keys))}", fontsize="small")
    return figure


def plot_comparison(recordings, zero: bool, plt):
    # The settings that differ between the recordings label them; the ones they share make the title.
    keys = [k for k in recordings[0].settings if k not in IGNORED_IN_LABELS]
    for r in recordings[1:]:
        keys += [k for k in r.settings if k not in keys and k not in IGNORED_IN_LABELS]
    differing = [k for k in keys if len({r.settings.get(k) for r in recordings}) > 1]
    shared = [k for k in keys if k not in differing]
    labels, by_note = labels_for(recordings, differing)
    if by_note:
        # The notes name the runs; the title keeps only what every run shares, and nothing a note may contradict.
        shared = [k for k in shared if k in ("os", "configuration", "gpu", "driver", "vsync", "samples_per_frame", "max_bounces", "bvh", "tone_mapping")]

    by_samples = all(r.until_samples() for r in recordings)
    count = len(recordings)
    figure, (fps_axis, bars_axis) = plt.subplots(2, 1, figsize=(13, 6 + 0.6 * count), layout="constrained",
                                                 gridspec_kw={"height_ratios": [3, max(2.0, 0.45 * count)]})

    for i, (recording, label) in enumerate(zip(recordings, labels)):
        x = recording.samples if by_samples else recording.time
        fps_axis.plot(x, recording.fps, label=textwrap.fill(label, width=55), color=color(i), linewidth=2)
    fps_axis.set_ylabel("FPS (frames / interval)")
    fps_axis.set_xlabel("samples per pixel" if by_samples else "time (s)")
    fps_axis.legend(fontsize="small", loc="upper left", bbox_to_anchor=(1.01, 1.0))
    fps_axis.grid(True, alpha=0.3)
    if zero:
        fps_axis_from_zero(fps_axis, recordings)

    # One horizontal bar per recording, in the order given (top first), each pass's mean ms stacked: every pass
    # that appears in any of them. Horizontal, so a long label has the figure's left side to itself.
    names = []
    for r in recordings:
        names += [n for n in r.passes if n not in names]
    positions = list(range(count))
    lefts = [0.0] * count
    for i, name in enumerate(names):
        means = [r.mean(r.passes[name]) if name in r.passes else 0.0 for r in recordings]
        bars_axis.barh(positions, means, left=lefts, label=name, color=color(i), height=0.6)
        lefts = [left + m for left, m in zip(lefts, means)]
    for position, total in zip(positions, lefts):
        bars_axis.annotate(f" {total:.2f} ms", (total, position), ha="left", va="center", fontsize="small")
    bars_axis.set_yticks(positions, [textwrap.fill(label, width=48) for label in labels], fontsize="small")
    bars_axis.invert_yaxis()
    bars_axis.set_xlim(0, max(lefts) * 1.15)
    bars_axis.set_xlabel("mean GPU ms per pass")
    bars_axis.legend(fontsize="small", loc="upper left", bbox_to_anchor=(1.01, 1.0))
    bars_axis.grid(True, axis="x", alpha=0.3)

    figure.suptitle(title(describe(recordings[0].settings, [k for k in shared if k in recordings[0].settings])), fontsize="small")
    return figure


def find_recordings(paths):
    """The .csv files given, and those inside the folders given, in name (= date) order."""
    found = []
    for path in paths:
        if path.is_dir():
            found += sorted(path.glob("*.csv"))
        elif path.suffix == ".csv":
            found.append(path)
        else:
            sys.exit(f"{path}: not a .csv nor a folder")
    if not found:
        sys.exit("no recordings found")
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("paths", nargs="+", type=Path, help=".csv recordings, or folders holding them")
    parser.add_argument("--skip", type=int, default=1, help="rows to drop at the start of each recording (warm-up; default 1)")
    parser.add_argument("--zero", action="store_true", help="start the FPS axis at 0 (honest scale for side-by-side graphs)")
    parser.add_argument("--output", type=Path, help="where to save the comparison (default: comparison.png next to the first recording)")
    parser.add_argument("--show", action="store_true", help="also open the graphs in a window")
    args = parser.parse_args()

    try:
        import matplotlib
        if not args.show:
            matplotlib.use("Agg")   # files only: no window, works without a display
        import matplotlib.pyplot as plt
    except ImportError:
        sys.exit("matplotlib is missing: python3 -m pip install matplotlib")

    recordings = [Recording(path, args.skip) for path in find_recordings(args.paths)]

    for recording in recordings:
        image = recording.path.with_suffix(".png")
        plot_one(recording, args.zero, plt).savefig(image, dpi=150)
        print(f"saved {image}")

    if len(recordings) > 1:
        image = args.output or recordings[0].path.parent / "comparison.png"
        plot_comparison(recordings, args.zero, plt).savefig(image, dpi=150)
        print(f"saved {image}")

    if args.show:
        plt.show()


if __name__ == "__main__":
    main()
