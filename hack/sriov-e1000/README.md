# Kubernetes software SR-IOV test backend

Imported from kubevirtci commit `68a05a071c241c53909469487feb2fe480201214`.
Driver changes after the import are maintained in this repository.

The Kubernetes virtual runner uses `sriov0` for netdevice, VFIO and switchdev
tests. QEMU supplies virtio management and test-wire NICs, with no igb devices.
The test-wire NIC is named `sriovext0` and connects the module's `sriovwire0`
port to the shared test network through a dedicated Linux bridge. Management
traffic stays on its own NIC. OpenShift retains its existing backend.

`CLUSTER_HAS_SOFTWARE_SRIOV=true` enables discovery of the synthetic PCI IDs
and driver names. Existing traffic, VLAN and switchdev offload assertions
remain in place. The runner installs matching kernel development packages,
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
