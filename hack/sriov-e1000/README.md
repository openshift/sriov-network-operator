# Software SR-IOV test NIC

This directory implements an x86_64-only, out-of-tree node module. It requires
neither a patched kernel nor a patched QEMU. The private PCI domain is `facb`,
separate from the existing fake GPU domain. Host PCI IDs are synthetic
`e1a5:1000` (PF) and `e1a5:100e` (VF).

The module exposes a PF netdev named `sriov0`, a PCI SR-IOV capability, and
MAC, VLAN and link-state netlink controls. VFs are created through the standard
`sriov_numvfs` attribute. Each VF has a software VFIO endpoint presenting
`8086:100e` to its guest, so an unmodified Linux `e1000` driver can use it.
There is no QEMU e1000 device in this path: stock QEMU uses `vfio-pci`.

VFIO supplies emulated-IOMMU groups and checked software DMA through
`vfio_dma_rw()`. A fake hardware IOMMU is unnecessary. The backend never maps
arbitrary host physical memory. MMIO and port I/O accesses are trapped through
VFIO; INTx notifications use eventfd, including automatic masking and unmask
notifications. Administrative MACs live in the PF policy and initialize the
VF EEPROM and receive address on every reset or reassignment.

Emulated IOMMU groups are named `kubevirtci-e1000`. VFIO's generic allocator
otherwise names them `vfio-noiommu`, which causes the SR-IOV device plugin to
select a nonexistent `/dev/vfio/noiommu-N` host path. The explicit name retains
VFIO's emulated-IOMMU semantics and lets the unmodified plugin mount the actual
`/dev/vfio/N` device into the launcher pod.

The module switches Ethernet frames between VFs on the same node. A VF's
administrative VLAN selects its isolated switching domain; guests see untagged
access ports. Guest tag injection on an administrative VLAN is rejected. This
is sufficient for the same-node connectivity cases in KubeVirt's SR-IOV suite.
There is currently no inter-node uplink, jumbo-frame support or hardware
acceleration. Migration must use KubeVirt's device detach/reattach flow, not
VFIO device-state migration. The PF netdev is a control endpoint, not an uplink.

The software backend registers the PCI driver name `vfio-pci` because the
provider's unmodified SR-IOV CNI/device plugin recognize that exact name. It
only binds the synthetic IDs in domain `facb`. It cannot coexist with a loaded
native `vfio_pci` driver; registration fails rather than replacing that driver.
Use dedicated software-SR-IOV test nodes, without physical VFIO devices.

## Cluster installation

`KUBEVIRT_WITH_SRIOV=true` installs this module on worker nodes through the
k8s-1.35, k8s-1.36 and k8s-1.37 provider setup scripts. The initial validated
runtime target is CentOS Stream 10 / k8s-1.37. Compilation has also been checked
with CentOS Stream 9's backported 5.14 headers, as used by k8s-1.35/1.36;
those providers still need runtime validation. Each node needs development headers matching
its exact running kernel; the installer does not upgrade that kernel.

Use a fresh provider image built with this branch's `vm.sh` and `dnsmasq.sh`.
Existing images contain the retired emulated PF, whose `sriov0` would conflict
with the new module. Updating the two provider scripts in a derivative image
is enough to remove that QEMU topology; no QEMU binary rebuild is needed:

```Dockerfile
FROM quay.io/kubevirtci/k8s-1.37:YOUR_BASE_TAG
COPY cluster-provision/centos10/scripts/vm.sh /vm.sh
COPY cluster-provision/centos10/scripts/dnsmasq.sh /dnsmasq.sh
```

Build from the repository root, select the resulting provider image through
the usual kubevirtci image settings, then start the cluster with
`KUBEVIRT_WITH_SRIOV=true`. Published guest disks can retain an unused old
udev naming rule; without the retired PCI device it has nothing to rename.

`install.sh` builds and installs the module, configures native-driver exclusion,
and enables `kubevirtci-e1000.service`. The service creates and verifies VFs on
boot, before kubelet. The installer refuses to replace an already loaded build
or reset a conflicting PF. Updating the module requires a fresh node. The
device plugin and CNI keep their existing `vfio-pci` and `sriov0` selectors.

Build against the node's exact kernel development tree:

```sh
make -C module KDIR=/lib/modules/$(uname -r)/build
```

The initial target is the k8s-1.37 CentOS Stream 10 node kernel (6.12 with
distribution backports). Available local kernel headers can provide an
additional compilation check, but cannot establish node interoperability.

## Validation

Local smoke-test scaffolding is kept in an ignored private directory rather
than shipped with the provider. It covers VFIO mappings, descriptor completion,
interrupt delivery, EEPROM checksums, active-assignment guards and reset/close.
Nested-KVM checks use the distribution's unmodified e1000 driver to exercise
MAC persistence, bidirectional traffic, same-VLAN connectivity and isolation.
These checks do not replace KubeVirt's selected SR-IOV e2e tests.

## Licensing

Installation scripts and build files use Apache-2.0. Original PF control glue
and its shared header are available under Apache-2.0 OR GPL-2.0-only; the GPL
alternative permits their use in this kernel module with GPL-only VFIO exports.
PCI/VFIO code adapted from GPL kernel/module code retains GPL-2.0-only. The
EEPROM implementation adapted from QEMU retains LGPL-2.1-or-later and its
upstream notices. See the individual source headers and the
[Linux kernel licensing rules](https://docs.kernel.org/process/license-rules.html).
