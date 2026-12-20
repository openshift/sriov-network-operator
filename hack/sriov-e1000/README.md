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

The original import only implements VFIO. The subsequent driver commits add
host VF netdevices, legacy forwarding and switchdev support required by this
runner adaptation. These commits must be used together.

Use dedicated x86_64 workers: this software backend owns the `vfio-pci` driver
name and cannot coexist with native `vfio_pci`. Updating a loaded build requires
a fresh node. This is a software test backend, not hardware acceleration.
