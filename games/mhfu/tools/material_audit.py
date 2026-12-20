"""Build a Vulkan preview or join runtime observations to a local material inventory."""

import argparse
import csv
from pathlib import Path
import re
import sys


def load_candidates(folder):
    header = Path(__file__).resolve().parents[3] / "platforms/psp/frontend/semantic_scene.hpp"
    enum = header.read_text().split("enum class MaterialClass", 1)[1].split("};", 1)[0]
    ids = dict(re.findall(r"^\s*(\w+)\s*=\s*(\d+),", enum, re.M))
    with (folder / "review_holds.csv").open(newline="") as stream:
        holds = {row["data_hash"].lower() for row in csv.DictReader(stream)}
    candidates = {}
    with (folder / "audit_candidates.csv").open(newline="") as stream:
        for row in csv.DictReader(stream):
            key = row["data_hash"].lower()
            cls = ids.get(row["class"])
            grade = row["confidence"]
            if (not re.fullmatch("[0-9a-f]{8}", key) or int(key, 16) == 0 or key in candidates
                    or not cls or not 1 <= int(cls) <= 15 or grade not in ("B", "C", "D")):
                raise ValueError(f"invalid or duplicate candidate {key}")
            if row["hold_reason"].strip():
                holds.add(key)
            candidates[key] = (cls, grade)
    return candidates, holds


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inventory", type=Path)
    parser.add_argument("--report", metavar="GAME_LOG", type=Path)
    args = parser.parse_args()
    candidates, holds = load_candidates(args.inventory)
    if not args.report:
        for key, (cls, grade) in sorted(candidates.items()):
            if key not in holds:
                print(key, cls, grade)
        return

    # Preserve separate observations for different palettes, stages and draw states.
    fields = "data clut stage zone flags mat proposed frames draws".split()
    output = csv.writer(sys.stdout)
    output.writerow([*fields, "inventory_class_id", "grade", "held"])
    count = 0
    with args.report.open(errors="replace") as stream:
        for line in stream:
            if "[vk][mat-count]" not in line:
                continue
            values = dict(re.findall(r"(\w+)=(-?[0-9a-f]+)", line))
            key = values["data"]
            output.writerow([*(values[f] for f in fields), *candidates.get(key, ("", "")), int(key in holds)])
            count += 1
    if not count:
        parser.error("no shutdown counts found, enable MHF_VK_DUMP_MAT_KEYS=1 and exit normally")


if __name__ == "__main__":
    main()
