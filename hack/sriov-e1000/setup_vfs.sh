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
    [[ $(basename "$(readlink -f "$vf/driver")") == kubevirtci-e1000-vf ]]
    [[ -d $vf/net ]]
done
ip link set sriov0 up
ip link set sriovwire0 up
if [[ -n ${UPLINK:-} ]]; then
    [[ $UPLINK =~ ^[a-zA-Z0-9_.:-]{1,15}$ && $UPLINK != sriov*wire* && $UPLINK != sriov0 ]]
    [[ -d /sys/class/net/$UPLINK ]]
    # Never attach a configured or default-route interface to the test wire.
    [[ -z $(ip -o addr show dev "$UPLINK" scope global) ]]
    [[ -z $(ip -4 route show default dev "$UPLINK") ]]
    [[ -z $(ip -6 route show default dev "$UPLINK") ]]
    if [[ ! -e /sys/class/net/sriovwirebr ]]; then
        ip link add name sriovwirebr type bridge
    fi
    [[ -d /sys/class/net/sriovwirebr/bridge ]]
    for port in sriovwire0 "$UPLINK"; do
        if [[ -e /sys/class/net/$port/master ]]; then
            [[ $(basename "$(readlink -f "/sys/class/net/$port/master")") == sriovwirebr ]]
        else
            ip link set "$port" master sriovwirebr
        fi
        ip link set "$port" mtu 9000 up
    done
    ip link set sriovwirebr type bridge mcast_snooping 0
    ip link set sriovwirebr up
fi
echo "Software SR-IOV ready: $vfs_count native VFs, optional VFIO and switchdev"
