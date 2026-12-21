# Virtual-cluster software SR-IOV test backend

Imported from kubevirtci commit `68a05a071c241c53909469487feb2fe480201214`.
Driver changes after the import are maintained in this repository.

The Kubernetes virtual runner uses `sriov0` for netdevice, VFIO and switchdev
tests. OpenShift retains three independent software PFs: `sriov0` on NUMA 0
and `sriov1`/`sriov2` on NUMA 1. Regular conformance selects `sriov0` and
`sriov2`; switchdev discovery can use the independent PFs. QEMU supplies only virtio management and test-wire
NICs. The module's `sriovwire0` port connects to the shared test network through
a dedicated Linux bridge; management traffic stays on its own NIC. Both guest
NUMA nodes and the NIC pins are retained.

`CLUSTER_HAS_SOFTWARE_SRIOV=true` enables discovery of the synthetic PCI IDs
and driver names. Existing traffic, VLAN and switchdev offload assertions
remain in place. Kubernetes installs matching kernel development packages,
builds the module and enables its persistent systemd setup before testing.
Use `SKIP_TEST=true` to provision only and `SKIP_DELETE=true` to retain nodes.

The native VF driver is `kubevirtci-e1000-vf`. Policies bind individual VFs to
the emulated `vfio-pci` backend and back through ordinary PCI driver binding.
The shared datapath enforces administrative MAC, VLAN/QoS and link state, and
switches local traffic or forwards it through `sriovwire0` to other workers.

Switchdev mode registers devlink ports and VF representors. TC flower rules
with supported L2/L3/L4 matches and a single redirect/drop action execute in
the module; their real packet/byte counters feed TC and OVS offload statistics.
Unsupported keys, actions and chains return `EOPNOTSUPP` for software fallback.
`in_hw` here means offloaded from the host OVS datapath to the software NIC,
not execution on physical hardware.

`tests/smoke.sh` runs on a disposable VM with the module freshly loaded, zero
VFs, iproute2/TC/devlink and network-namespace support. It checks native traffic,
VLAN isolation and QoS, link state, an external test wire, representor forwarding,
TC redirects/counters, mixed native/VFIO rebinding and repeated lifecycle changes.
When OVS is installed it also checks actual OVS offloaded traffic and counters.
Do not run the destructive smoke suite on a cluster worker with allocations.

Use dedicated x86_64 workers: this software backend owns the `vfio-pci` driver
name and cannot coexist with native `vfio_pci`. Updating a loaded build requires
a fresh node. This is a software test backend, not hardware acceleration.

OpenShift uses `install-ocp.sh` to build the same sources with the release's
Driver Toolkit and verify the module matches the workers' exact kernel. A
worker MachineConfig starts the cached loader image before OVS, kubelet and
SR-IOV configuration. It loads `pf_nodes=0,1,1` to preserve the previous PF placement and leaves
VF creation and binding to the operator's policies. The loader locates the
virtio wire by its attested MAC, refuses management or other owned links,
and attaches one dedicated wire bridge per PF. Three virtio test wires retain
the old NIC NUMA pins (0, 1, 1). Host OVS/OVN bridges stay intact.

The loader image is pulled onto every worker before rollout and is started
with `--pull=never`, retaining the existing registry credential/cache flow.
The MachineConfig contains the registry pull credential; keep generated
artifacts private. Kernel updates require rebuilding and deploying the matching
loader image. Artifacts are under the private `/tmp/software-sriov-ocp.*`
directory printed by the runner.

Run `python3 hack/sriov-e1000/tests/test_lanes.py` to check both generated kcli
topologies and the OpenShift MachineConfig payload without provisioning a
cluster. It requires Python 3 and PyYAML (also a kcli dependency). Existing
support for physical NIC drivers in the general conformance helpers remains
available outside these dedicated software-device topologies.

`tests/smoke-ocp-loader.sh` exercises the OpenShift image entrypoint in a
disposable two-NUMA-node VM, with the module at `/opt/software-sriov` and an
three unconfigured virtio wires (MAC suffixes 02, 03, 04). It checks each PF
and VF NUMA placement, rejects configured or
foreign-owned wires, and verifies repeated loads preserve VF counts, binding
and VLAN policy. It can run before `tests/smoke.sh`; no OCP cluster is needed.

`pf_nodes` is optional; omitting it retains one PF and the existing `numa_node`
parameter. Each listed node creates a PCI PF at `facb:00:0N.0`, named `sriovN`,
with independent policies, native/VFIO VFs, devlink ports, TC flows and a
`sriovwireN` transport. `tests/smoke-multi-pf.sh` checks independent concurrent
PF traffic, VLANs, switchdev/TC and VFIO binding in a disposable VM.
