# Kubernetes virtual test NIC

Copied without driver changes from `kubevirtci` commit
`68a05a071c241c53909469487feb2fe480201214`, directory
`cluster-up/cluster/sriov-e1000` (the six software SR-IOV commits ending there).
Source file licensing notices are preserved.

`hack/run-e2e-conformance-virtual-cluster.sh` installs this module on each
Kubernetes worker after reboot. QEMU provides a virtio management NIC and
retains the existing netdevice and optional switchdev test PFs. The module creates PF `sriov0` (`e1a5:1000`) and seven VFs (`e1a5:100e`). The
runner registers these IDs in the deployed operator's supported NIC ConfigMap.
The installer builds against the worker's exact kernel, installs the module,
and enables `kubevirtci-e1000.service` to recreate VFs on boot.

Run the Kubernetes virtual runner as usual. Set `SKIP_TEST=true` to provision
without running conformance, and `SKIP_DELETE=true` to retain the cluster.
The OpenShift runner is unchanged.

This x86_64 module provides VFIO VFs presenting an e1000 NIC to guests. It
supports traffic between VFs on the same worker and administrative MAC/VLAN
controls. It has no host VF netdevices, inter-worker uplink or switchdev mode.
The standalone VFIO policy/allocation test selects this PF when the runner
exports `SRIOV_SOFTWARE_VFIO=true`. General netdevice discovery retains its
`sriovtest0` filter; optional switchdev tests retain their mock PF. Tests that
mix native VFIO and netdevice on one PF are incompatible with this backend:
the module owns the `vfio-pci` name and cannot bind the native igb VFs. The full
conformance suite is therefore not expected to pass with this module loaded.

Use dedicated workers: the module owns the `vfio-pci` driver name and cannot
coexist with native `vfio_pci`. Updating a loaded build requires a fresh node.
Kernel development packages matching the running kernel must be available.
