#!/usr/bin/env python3
"""Check actual PipeWire links, rather than only the bridge's selected label."""
import json
import subprocess
import sys

graph = json.loads(subprocess.check_output(["pw-dump"], text=True))
if sys.argv[1] == "--default":
    configured = {
        prop["key"]: prop["value"]["name"]
        for item in graph
        if item["type"] == "PipeWire:Interface:Metadata"
        and item.get("props", {}).get("metadata.name") == "default"
        for prop in item["metadata"]
        if prop["key"] in ("default.audio.sink", "default.configured.audio.sink")
    }
    sys.exit(0 if len(configured) == 2 and set(configured.values()) == {sys.argv[2]} else 1)

names = {
    item["id"]: item.get("info", {}).get("props", {}).get("node.name")
    for item in graph
    if item["type"] == "PipeWire:Interface:Node"
}
if sys.argv[1] == "--siblings":
    sinks = {ident for ident, name in names.items() if name == sys.argv[2]}
    links = {
        (item["info"]["output-node-id"], item["info"]["input-node-id"])
        for item in graph
        if item["type"] == "PipeWire:Interface:Link"
        and item["info"]["output-node-id"] in sinks
        and names.get(item["info"]["input-node-id"]) == "saucefx.capture"
    }
    if (len(sinks) == len(links) == len({dst for _, dst in links}) == 2
            and {src for src, _ in links} == sinks):
        sys.exit(0)
    sys.exit(f"expected one capture per sink {sinks}, got {links}")

renders = {ident for ident, name in names.items() if name == "saucefx.render"}
targets = {
    names.get(item["info"]["input-node-id"])
    for item in graph
    if item["type"] == "PipeWire:Interface:Link"
    and item["info"]["output-node-id"] in renders
}
expected = sys.argv[1]
if expected == "none":
    sys.exit(0 if not renders and not targets else 1)
sys.exit(0 if targets == {expected} else 1)
