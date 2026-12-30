"""Compare the packaged applications with the frozen producers and their ELF imports."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


target = json.loads(os.environ["TARGET_JSON"])
pins = {}
for binding in json.loads(os.environ["DEPENDENCIES_JSON"]):
    version = f"{binding['version']}-{binding['revision']}"
    if target["family"] == "deb":
        pins[binding["package"]] = f" (= {version}~{target['codename']})"
    else:
        pins[binding["package"]] = f" = {version}.{target['disttag']}"

package, = sys.argv[1:]
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory) / "usr"
    if target["family"] == "deb":
        requires = subprocess.check_output(["dpkg-deb", "-f", package, "Depends"], text=True).split(",")
        subprocess.run(["dpkg-deb", "-x", package, directory], check=True)
    else:
        requires = subprocess.check_output(["rpm", "-qp", "--requires", package], text=True).splitlines()
        modes = subprocess.check_output(["rpm", "-qp", "--qf", "[%{FILEMODES:perms} %{FILENAMES}\n]", package], text=True)
        for entry in modes.splitlines():
            if entry.startswith("d") and (entry[5] == "w" or entry[8] == "w"):
                raise SystemExit(f"Unexpected writable package directory: {entry}")
        data = subprocess.check_output(["rpm2cpio", package])
        subprocess.run(["cpio", "--quiet", "-id", "--no-absolute-filenames"], cwd=directory, input=data, check=True)

    for path in ["web/index.html", "manager-web/index.html"]:
        if not (root / "share/codexui" / path).is_file():
            raise SystemExit(f"Missing application asset {path}")

    dynamic = ""
    for binary in ["codex-ui", "codex-manager"]:
        entries = subprocess.check_output(["readelf", "-d", root / "bin" / binary], text=True)
        dynamic += entries
        paths = [path for group in re.findall(r"\((?:RUNPATH|RPATH)\).*?\[([^]]*)\]", entries) for path in group.split(":")]
        if any("/tmp/" in path for path in paths):
            raise SystemExit(f"Build path in {binary}: {paths}")
        if target["id"] == "raspberrypios-bookworm-arm64":
            private = "$ORIGIN/../lib/codexui/lib"
            if private not in paths or any(path != private and not re.fullmatch(r"/usr/lib/[^/]+/snode\.c/.+", path) for path in paths):
                raise SystemExit(f"Unexpected private runtime search paths in {binary}: {paths}")

    modules = set(re.findall(r"\(NEEDED\).*?\[lib(snodec-[^.]+)\.so\.", dynamic))
    if target["family"] == "deb" and "snodec-mcp" in modules:
        modules.add("snodec-jsonrpc")
    expected = {name + pins["snodec"] for name in modules} | {"aisuite" + pins["aisuite"]}
    actual = {item.strip() for item in requires if item.strip().startswith(("snodec", "aisuite"))}
    transports = {"snodec-net-in-stream-tls", "snodec-net-in6-stream-tls", "snodec-net-rc-stream-legacy",
                  "snodec-net-rc-stream-tls", "snodec-websocket-client"}
    if transports - modules:
        raise SystemExit(f"Distribution build missing optional transports {transports - modules}")
    if expected != actual:
        raise SystemExit(f"Missing {expected - actual}, unexpected {actual - expected}")

    if target["id"] == "raspberrypios-bookworm-arm64":
        if any(dep.strip().startswith(("libqt6", "libkf6", "sonnet6")) for dep in requires):
            raise SystemExit("Private desktop runtime depends on system Qt or Sonnet")
        plugins = root / "lib/codexui/plugins"
        for path in ["platforms/libqxcb.so", "platforms/libqwayland-generic.so", "kf6/sonnet/sonnet_hunspell.so"]:
            if not (plugins / path).is_file():
                raise SystemExit(f"Missing desktop plugin {path}")
