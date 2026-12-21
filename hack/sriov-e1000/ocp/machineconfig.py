#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Render the worker boot configuration for a cached software SR-IOV image."""
import base64
import json
import pathlib
import re
import sys


def render(work, name):
    image = (work / "image").read_text().strip()
    if not re.fullmatch(
        r"[a-zA-Z0-9.-]+/software-sriov-build/software-sriov@sha256:[0-9a-f]{64}",
        image,
    ):
        raise ValueError("Expected a digest-pinned software SR-IOV image")
    rows = [line.split() for line in (work / "targets.tsv").read_text().splitlines()]
    if not rows or any(
        len(row) != 2
        or not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9.-]*", row[0])
        or not re.fullmatch(r"(?:[0-9a-f]{2}:){5}[0-9a-f]{2}", row[1])
        for row in rows
    ):
        raise ValueError("Expected worker hostname and wire MAC rows")
    if len({row[0] for row in rows}) != len(rows) or len({row[1] for row in rows}) != len(rows):
        raise ValueError("Duplicate worker hostname or wire MAC")
    kernel = (work / "kernel").read_text().strip()
    if not re.fullmatch(r"[a-zA-Z0-9_.+-]+", kernel):
        raise ValueError("Invalid kernel release")
    start = f"""#!/usr/bin/env bash
set -Eeuo pipefail
exec 9>/run/software-sriov.lock
flock 9
mac=$(awk -v node="$(hostname)" '$1 == node {{print $2; found++}} END {{if (found != 1) exit 1}}' /etc/software-sriov/targets.tsv)
[[ -n $mac ]]
exec podman run --rm --pull=never --privileged --network=host --pid=host \\
  --volume=/sys:/sys --volume=/usr/lib/modules:/usr/lib/modules:ro \\
  '{image}' "$mac" '{kernel}'
"""
    files = []

    def add_file(path, contents, mode=0o644):
        files.append({"path": path, "mode": mode, "contents": {
            "source": "data:;base64," + base64.b64encode(contents.encode()).decode(),
        }})

    add_file("/usr/local/bin/software-sriov-start", start, 0o755)
    add_file("/etc/software-sriov/targets.tsv", (work / "targets.tsv").read_text())
    add_file("/etc/software-sriov/certs/ca.crt", (work / "ca.crt").read_text())
    add_file("/etc/software-sriov/pull-auth.json", (work / "pull-auth.json").read_text(), 0o600)
    matches = ",".join([
        "driver:kubevirtci-e1000-pf", "driver:kubevirtci-e1000-vf",
        *[f"interface-name:sriovwire{i}" for i in range(3)],
        "interface-name:sriovwirebr", "interface-name:sriovwirebr1", "interface-name:sriovwirebr2",
        *[f"mac:{row[1][:-2]}{suffix}" for row in rows for suffix in ("02", "03", "04")],
    ])
    add_file("/etc/NetworkManager/conf.d/90-software-sriov.conf",
             f"[device-software-sriov]\nmatch-device={matches}\nmanaged=0\n")
    add_file("/etc/modprobe.d/software-sriov.conf",
             "blacklist vfio_pci\ninstall vfio-pci /usr/local/bin/software-sriov-start\n")
    unit = """[Unit]
Description=Load the kernel-matched software SR-IOV NIC
Wants=systemd-udev-settle.service
After=systemd-udev-settle.service
Before=ovs-vswitchd.service kubelet.service sriov-config.service sriov-config-post-network.service
[Service]
Type=oneshot
RemainAfterExit=yes
TimeoutStartSec=300
ExecStart=/usr/local/bin/software-sriov-start
[Install]
WantedBy=multi-user.target
"""
    return {
        "apiVersion": "machineconfiguration.openshift.io/v1", "kind": "MachineConfig",
        "metadata": {"name": name, "labels": {"machineconfiguration.openshift.io/role": "worker"}},
        "spec": {"config": {
            "ignition": {"version": "3.2.0"}, "storage": {"files": files},
            "systemd": {"units": [
                {"name": "software-sriov.service", "enabled": True, "contents": unit},
                {"name": "kubelet.service", "dropins": [{"name": "30-software-sriov.conf",
                 "contents": "[Unit]\nRequires=software-sriov.service\nAfter=software-sriov.service\n"}]},
            ]},
        }},
    }


if __name__ == "__main__":
    json.dump(render(pathlib.Path(sys.argv[1]), sys.argv[2]), sys.stdout, indent=2)
    print()
