#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Boot-time setup: policy and packet processing stay entirely in the module.
set -euo pipefail

vfs_count=${VFS_COUNT:-7}
[[ $(uname -m) == x86_64 && $vfs_count =~ ^[1-7]$ ]]
modprobe vfio_iommu_type1
if [[ ! -e /sys/module/kubevirtci_e1000 ]]; then
    modprobe kubevirtci_e1000 "num_vfs=$vfs_count"
fi
pf=/sys/bus/pci/devices/facb:00:00.0
[[ $(cat "$pf/vendor") == 0xe1a5 && $(cat "$pf/device") == 0x1000 ]]
[[ $(readlink -f /sys/class/net/sriov0/device) == "$(readlink -f "$pf")" ]]
current=$(cat "$pf/sriov_numvfs")
if [[ $current == 0 ]]; then
    echo "$vfs_count" > "$pf/sriov_numvfs"
elif [[ $current != "$vfs_count" ]]; then
    echo "Existing VF count $current differs from requested $vfs_count; refusing to reset devices" >&2
    exit 1
fi
for ((index = 0; index < vfs_count; index++)); do
    vf=$(readlink -f "$pf/virtfn$index")
    [[ $(basename "$(readlink -f "$vf/driver")") == vfio-pci ]]
    [[ -d $vf/vfio-dev && -e $vf/iommu_group ]]
done
ip link set sriov0 up
echo "Software SR-IOV ready: $vfs_count e1000-compatible VFs"
