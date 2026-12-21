#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run on a dedicated worker; --check performs the pre-build host preflight.
set -Eeuo pipefail
check=false
if [[ ${1:-} == --check ]]; then check=true; shift; fi
mac=$1 kernel=$2
[[ $mac =~ ^([0-9a-f]{2}:){5}[0-9a-f]{2}$ && $(uname -r) == "$kernel" ]]
[[ $(uname -m) == x86_64 && -d /sys/devices/system/node/node1 ]]
[[ $(cat /proc/sys/kernel/modules_disabled) == 0 ]]
[[ ! -r /sys/kernel/security/lockdown || $(cat /sys/kernel/security/lockdown) == *'[none]'* ]]
names=()
for path in /sys/class/net/*; do
    # A Linux bridge can inherit the wire's MAC. Select the attested virtio
    # device, never the bridge or another virtual netdev with the same address.
    if [[ $(cat "$path/address") == "$mac" && -e $path/device/driver &&
          $(basename "$(readlink -f "$path/device/driver")") == virtio_net ]]; then
        names+=("${path##*/}")
    fi
done
[[ ${#names[@]} == 1 ]]
uplink=${names[0]}
[[ $(basename "$(readlink -f "/sys/class/net/$uplink/device/driver")") == virtio_net ]]
[[ -z $(ip -o addr show dev "$uplink" scope global) ]]
[[ -z $(ip -4 route show default dev "$uplink") ]]
[[ -z $(ip -6 route show default dev "$uplink") ]]
if [[ -e /sys/class/net/$uplink/master ]]; then
    [[ $(basename "$(readlink -f "/sys/class/net/$uplink/master")") == sriovwirebr ]]
fi
pf=/sys/bus/pci/devices/facb:00:00.0
if [[ -e /sys/module/kubevirtci_e1000 ]]; then
    [[ $(cat "$pf/vendor") == 0xe1a5 && $(cat "$pf/device") == 0x1000 ]]
    [[ $(cat "$pf/numa_node") == 1 ]]
    # Preflight must not reboot a worker with live VF allocations.
    if $check; then [[ $(cat "$pf/sriov_numvfs") == 0 ]]; fi
else
    [[ ! -e $pf && ! -e /sys/class/net/sriov0 ]]
fi
if $check; then exit 0; fi
[[ $(modinfo -F vermagic /opt/software-sriov/kubevirtci_e1000.ko) == "$kernel "* ]]
if [[ ! -e /sys/module/kubevirtci_e1000 ]]; then
    # Refuse an in-use native VFIO driver; never detach physical devices.
    if [[ -e /sys/module/vfio_pci ]]; then modprobe -r vfio_pci; fi
    [[ ! -e /sys/bus/pci/drivers/vfio-pci ]]
    modprobe vfio_iommu_type1
    insmod /opt/software-sriov/kubevirtci_e1000.ko num_vfs=7 numa_node=1
fi
[[ $(cat "$pf/vendor") == 0xe1a5 && $(cat "$pf/device") == 0x1000 ]]
[[ $(cat "$pf/numa_node") == 1 ]]
[[ $(readlink -f /sys/class/net/sriov0/device) == "$(readlink -f "$pf")" ]]
# Policies own VF counts and binding. Repeated modprobe requests must preserve them.
if [[ ! -e /sys/class/net/sriovwirebr ]]; then
    ip link add name sriovwirebr type bridge
fi
[[ -d /sys/class/net/sriovwirebr/bridge ]]
for port in sriovwire0 "$uplink"; do
    if [[ -e /sys/class/net/$port/master ]]; then
        [[ $(basename "$(readlink -f "/sys/class/net/$port/master")") == sriovwirebr ]]
    else
        ip link set "$port" master sriovwirebr
    fi
    ip link set "$port" mtu 9000 up
done
ip link set sriovwirebr type bridge mcast_snooping 0
ip link set sriovwirebr up
ip link set sriov0 up
echo "Software SR-IOV loaded: $(hostname), $kernel, NUMA 1, wire $uplink"
