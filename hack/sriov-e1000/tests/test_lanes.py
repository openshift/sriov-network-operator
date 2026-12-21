#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check virtual lane topology and the OCP boot payload without a cluster."""
import base64
import importlib.util
import pathlib
import subprocess
import sys
import tempfile
import unittest

import yaml

sys.dont_write_bytecode = True

ROOT = pathlib.Path(__file__).resolve().parents[3]
SOURCE = ROOT / "hack/sriov-e1000"
spec = importlib.util.spec_from_file_location("machineconfig", SOURCE / "ocp/machineconfig.py")
machineconfig = importlib.util.module_from_spec(spec)
spec.loader.exec_module(machineconfig)


class LaneTopologyTests(unittest.TestCase):
    def test_virtual_lanes_only_supply_virtio_wires(self):
        for filename in ["run-e2e-conformance-virtual-cluster.sh", "run-e2e-conformance-virtual-ocp.sh"]:
            with self.subTest(lane=filename), tempfile.TemporaryDirectory() as directory:
                source = (ROOT / "hack" / filename).read_text()
                start = source.index('cat <<EOF > ./${cluster_name}-plan.yaml')
                end = source.index("kcli create cluster", start)
                variables = (
                    "cluster_name=lane-test; domain_name=lab; cluster_version=1.37.1; "
                    "OCP_RELEASE_TYPE=stable; OCP_VERSION=5.0.4; NUM_OF_WORKERS=3; "
                    "api_ip=192.0.2.10; virtual_router_id=10\n"
                )
                subprocess.run(["bash", "-euo", "pipefail", "-c", variables + source[start:end]],
                               cwd=directory, check=True)
                plan = yaml.safe_load((pathlib.Path(directory) / "lane-test-plan.yaml").read_text())
                self.assertEqual(len(plan["vmrules"]), 3)
                macs = set()
                for rule in plan["vmrules"]:
                    worker = next(iter(rule.values()))
                    management, *wires = worker["nets"]
                    ocp = "ocp" in filename
                    expected_nodes = [0, 1, 1] if ocp else [1]
                    self.assertEqual(management["type"], "virtio")
                    self.assertEqual(management["numa"], 0)
                    self.assertEqual(management["name"], plan["network"])
                    self.assertEqual([wire["numa"] for wire in wires], expected_nodes)
                    for index, wire in enumerate(wires):
                        self.assertEqual(wire["type"], "virtio")
                        self.assertEqual(wire["name"], "lane-test")
                        self.assertTrue(wire["noconf"])
                        self.assertTrue(wire["mac"].endswith(f":{index + 2:02x}"))
                        macs.add(wire["mac"])
                    self.assertFalse(any(nic.get("vfio") for nic in worker["nets"]))
                    memory = 4096 if "ocp" in filename else 2048
                    self.assertEqual(worker["numa"], [
                        {"id": 0, "vcpus": "0,2,4", "memory": memory},
                        {"id": 1, "vcpus": "1,3,5", "memory": memory},
                    ])
                    cpus = [int(cpu) for node in worker["numa"] for cpu in node["vcpus"].split(",")]
                    self.assertEqual(sorted(cpus), list(range(worker["numcpus"])))
                    self.assertEqual(sum(node["memory"] for node in worker["numa"]), plan["worker_memory"])
                self.assertEqual(len(macs), 9 if "ocp" in filename else 3)
                self.assertIn('export CLUSTER_HAS_SOFTWARE_SRIOV=true', source)
                expected_filter = "sriov[02]" if "ocp" in filename else "sriov0"
                self.assertIn(f'export SRIOV_NODE_AND_DEVICE_NAME_FILTER="^.*:{expected_filter}$"', source)
                self.assertNotRegex(source, r"\bigb(?:vf)?\b|mock_smartnic|switchdev-mock-driver")


class MachineConfigTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.work = pathlib.Path(self.directory.name)
        (self.work / "image").write_text(
            "registry.example/software-sriov-build/software-sriov@sha256:" + "a" * 64
        )
        (self.work / "kernel").write_text("6.12.0.el10.x86_64")
        (self.work / "ca.crt").write_text("test registry CA")
        (self.work / "pull-auth.json").write_text('{"auths":{}}')
        (self.work / "targets.tsv").write_text(
            "ocp-worker-0.lab 52:54:00:fb:00:02\nocp-worker-1.lab 52:54:00:fb:01:02\n"
        )

    def test_worker_payload_loads_cached_module_before_network_consumers(self):
        config = machineconfig.render(self.work, "99-worker-software-sriov")
        self.assertEqual(config["metadata"]["labels"], {"machineconfiguration.openshift.io/role": "worker"})
        ignition = config["spec"]["config"]
        files = {f["path"]: base64.b64decode(f["contents"]["source"].split(",", 1)[1]).decode()
                 for f in ignition["storage"]["files"]}
        start = files["/usr/local/bin/software-sriov-start"]
        self.assertIn("--pull=never", start)
        self.assertIn("flock 9", start)
        self.assertIn("--volume=/usr/lib/modules:/usr/lib/modules:ro", start)
        self.assertIn("6.12.0.el10.x86_64", start)
        subprocess.run(["bash", "-n"], input=start, text=True, check=True)
        auth = next(f for f in ignition["storage"]["files"] if f["path"] == "/etc/software-sriov/pull-auth.json")
        self.assertEqual(auth["mode"], 0o600)
        self.assertIn("blacklist vfio_pci", files["/etc/modprobe.d/software-sriov.conf"])
        nm = files["/etc/NetworkManager/conf.d/90-software-sriov.conf"]
        self.assertIn("driver:kubevirtci-e1000-vf", nm)
        for suffix in ("02", "03", "04"):
            self.assertIn(f"mac:52:54:00:fb:01:{suffix}", nm)
        for name in ("sriovwire0", "sriovwire1", "sriovwire2", "sriovwirebr1", "sriovwirebr2"):
            self.assertIn(f"interface-name:{name}", nm)
        units = {unit["name"]: unit for unit in ignition["systemd"]["units"]}
        self.assertIn("Before=ovs-vswitchd.service kubelet.service", units["software-sriov.service"]["contents"])
        self.assertIn("Requires=software-sriov.service", units["kubelet.service"]["dropins"][0]["contents"])

    def test_rejects_unpinned_or_injected_image_reference(self):
        for image in ["registry.example/software-sriov:latest", "'; touch /tmp/injected; '"]:
            with self.subTest(image=image):
                (self.work / "image").write_text(image)
                with self.assertRaises(ValueError):
                    machineconfig.render(self.work, "test")

    def test_rejects_duplicate_worker_or_mac(self):
        for row in ["ocp-worker-0.lab 52:54:00:fb:01:02", "ocp-worker-1.lab 52:54:00:fb:00:02"]:
            with self.subTest(row=row):
                (self.work / "targets.tsv").write_text("ocp-worker-0.lab 52:54:00:fb:00:02\n" + row + "\n")
                with self.assertRaises(ValueError):
                    machineconfig.render(self.work, "test")

    def test_rejects_invalid_kernel_argument(self):
        (self.work / "kernel").write_text("6.12'; exit 0")
        with self.assertRaises(ValueError):
            machineconfig.render(self.work, "test")


if __name__ == "__main__":
    unittest.main()
