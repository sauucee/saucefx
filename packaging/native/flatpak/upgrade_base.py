"""Select and independently check a stable Flatpak upgrade base."""
import json
from pathlib import Path
import re
import sys

NUMBER = r"(?:0|[1-9][0-9]*)"
CORE = rf"({NUMBER})\.({NUMBER})\.({NUMBER})"
PRE_ID = rf"(?:{NUMBER}|[0-9]*[A-Za-z-][0-9A-Za-z-]*)"
BUILD = r"(?:\+[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?"
STABLE = re.compile(CORE + BUILD)
CANDIDATE = re.compile(CORE + rf"(?:-{PRE_ID}(?:\.{PRE_ID})*)?" + BUILD)
BUNDLE = re.compile(r"SauceFX-(.+)-x86_64\.flatpak")


def core(match):
    return tuple(map(int, match.groups()))


def candidate_core(version):
    match = CANDIDATE.fullmatch(version)
    if not match:
        sys.exit(f"invalid upgrade candidate: {version}")
    # A stable base at the same core is equal to a stable candidate or
    # newer than a prerelease. Build metadata never affects precedence.
    return core(match)


def select(current, pages):
    target = candidate_core(current)
    eligible = []
    for page in pages:  # gh api --paginate --slurp
        for release in page:
            if release["draft"] or release["prerelease"]:
                continue
            tag = release["tag_name"]
            match = STABLE.fullmatch(tag[1:]) if tag.startswith("v") else None
            if not match or core(match) >= target:
                continue
            expected = f"SauceFX-{tag[1:]}-x86_64.flatpak"
            if any(asset["name"] == expected for asset in release["assets"]):
                eligible.append((core(match), tag))
    if not eligible:
        sys.exit(f"no eligible stable Flatpak release older than {current}")
    return max(eligible)[1]


def bundle_version(path):
    match = BUNDLE.fullmatch(Path(path).name)
    if not match:
        sys.exit(f"invalid upgrade bundle name: {path}")
    return match[1]


def check(old, new):
    base = STABLE.fullmatch(bundle_version(old))
    if not base or core(base) >= candidate_core(bundle_version(new)):
        sys.exit(f"invalid upgrade: expected a strictly older stable base: {old} -> {new}")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "select":
        print(select(sys.argv[2], json.load(sys.stdin)))
    elif len(sys.argv) == 4 and sys.argv[1] == "check":
        check(*sys.argv[2:])
    else:
        sys.exit("usage: upgrade_base.py select VERSION < pages.json | check OLD NEW")
