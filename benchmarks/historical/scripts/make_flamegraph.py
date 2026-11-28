#!/usr/bin/env python3
"""Turn `perf script` stacks into a self-contained SVG flame graph."""

from collections import Counter, defaultdict
import html
import re
import sys


FRAME_HEIGHT = 18
SVG_WIDTH = 1600
TITLE_HEIGHT = 42


def clean_frame(line: str) -> str:
    value = line.strip()
    parts = value.split(None, 1)
    if len(parts) == 2 and re.fullmatch(r"[0-9a-f]+", parts[0]):
        value = parts[1]
    value = re.sub(r"\+0x[0-9a-f]+", "", value)
    value = re.sub(r"\s+\([^)]*\)$", "", value)
    return value.replace(";", ":")


def read_stacks(path: str) -> Counter:
    folded = Counter()
    current = []

    def finish() -> None:
        if current:
            folded[";".join(reversed(current))] += 1
            current.clear()

    with open(path, encoding="utf-8", errors="replace") as stream:
        for raw in stream:
            if raw.startswith("\t") or raw.startswith(" "):
                frame = clean_frame(raw)
                if frame:
                    current.append(frame)
            elif raw.strip():
                finish()
            else:
                finish()
        finish()
    return folded


def make_tree(folded: Counter) -> dict:
    root = {"name": "all", "value": 0, "children": {}}
    for stack, count in folded.items():
        node = root
        node["value"] += count
        for frame in stack.split(";"):
            child = node["children"].setdefault(
                frame, {"name": frame, "value": 0, "children": {}})
            child["value"] += count
            node = child
    return root


def colour(name: str) -> str:
    value = sum((index + 1) * ord(char) for index, char in enumerate(name))
    hue = 25 + value % 335
    saturation = 55 + value % 20
    lightness = 72 if value % 3 else 78
    return "hsl(%d,%d%%,%d%%)" % (hue, saturation, lightness)


def render_node(node: dict, x: float, depth: int, total: int, output: list) -> None:
    width = SVG_WIDTH * node["value"] / total
    if depth:
        y = TITLE_HEIGHT + (max_depth - depth) * FRAME_HEIGHT
        output.append('<g><title>%s (%.2f%%, %d samples)</title>' %
                      (html.escape(node["name"]), node["value"] * 100 / total,
                       node["value"]))
        output.append('<rect x="%.3f" y="%d" width="%.3f" height="%d" '
                      'fill="%s" stroke="#ffffff" stroke-width="0.5"/>' %
                      (x, y, max(width, 0.2), FRAME_HEIGHT - 1,
                       colour(node["name"])))
        if width >= 24:
            label = node["name"]
            max_chars = max(1, int(width / 7))
            if len(label) > max_chars:
                label = label[:max_chars - 1] + "..."
            output.append('<text x="%.3f" y="%d" font-size="11" '
                          'font-family="Verdana" fill="#111">%s</text>' %
                          (x + 3, y + 13, html.escape(label)))
        output.append('</g>')

    cursor = x
    for child in sorted(node["children"].values(),
                        key=lambda value: (-value["value"], value["name"])):
        render_node(child, cursor, depth + 1, total, output)
        cursor += SVG_WIDTH * child["value"] / total


def find_depth(node: dict, depth: int = 0) -> int:
    if not node["children"]:
        return depth
    return max(find_depth(child, depth + 1) for child in node["children"].values())


def write_svg(tree: dict, path: str) -> None:
    global max_depth
    max_depth = find_depth(tree)
    height = TITLE_HEIGHT + max_depth * FRAME_HEIGHT + 28
    shapes = []
    render_node(tree, 0, 0, tree["value"], shapes)
    with open(path, "w", encoding="utf-8") as stream:
        stream.write('<?xml version="1.0" standalone="no"?>\n')
        stream.write('<svg version="1.1" width="%d" height="%d" '
                     'viewBox="0 0 %d %d" xmlns="http://www.w3.org/2000/svg">\n' %
                     (SVG_WIDTH, height, SVG_WIDTH, height))
        stream.write('<title>LabChat CPU Flame Graph</title>\n')
        stream.write('<rect width="100%%" height="100%%" fill="#f8f8f8"/>\n')
        stream.write('<text x="12" y="24" font-size="18" '
                     'font-family="Verdana">LabChat CPU Flame Graph</text>\n')
        stream.write("\n".join(shapes))
        stream.write("\n</svg>\n")


def write_hotspots(folded: Counter, path: str) -> None:
    inclusive = Counter()
    for stack, count in folded.items():
        for frame in set(stack.split(";")):
            inclusive[frame] += count
    total = sum(folded.values())
    with open(path, "w", encoding="utf-8") as stream:
        stream.write("samples=%d\n" % total)
        stream.write("inclusive_sample_count\tinclusive_percent\tsymbol\n")
        for frame, count in inclusive.most_common(80):
            stream.write("%d\t%.2f%%\t%s\n" %
                         (count, count * 100 / total, frame))


def main() -> int:
    if len(sys.argv) != 4:
        print("usage: make_flamegraph.py PERF_SCRIPT FOLDED SVG", file=sys.stderr)
        return 2
    folded = read_stacks(sys.argv[1])
    with open(sys.argv[2], "w", encoding="utf-8") as stream:
        for stack, count in sorted(folded.items()):
            stream.write("%s %d\n" % (stack, count))
    write_svg(make_tree(folded), sys.argv[3])
    write_hotspots(folded, sys.argv[3].rsplit(".", 1)[0] + "-hotspots.txt")
    print("samples=%d stacks=%d" % (sum(folded.values()), len(folded)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
