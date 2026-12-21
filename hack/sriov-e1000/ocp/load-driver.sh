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
nodes=(0 1 1)
uplinks=()
bridges=(sriovwirebr sriovwirebr1 sriovwirebr2)
for index in 0 1 2; do
    printf -v wire_mac '%s%02x' "${mac%??}" "$((index + 2))"
    names=()
    for path in /sys/class/net/*; do
        # Bridges inherit wire MACs; only the attested virtio device is eligible.
        if [[ $(cat "$path/address") == "$wire_mac" && -e $path/device/driver &&
              $(basename "$(readlink -f "$path/device/driver")") == virtio_net ]]; then
            names+=("${path##*/}")
        fi
    done
    [[ ${#names[@]} == 1 ]]
    uplink=${names[0]}
    uplinks+=("$uplink")
    [[ -z $(ip -o addr show dev "$uplink" scope global) ]]
    [[ -z $(ip -4 route show default dev "$uplink") ]]
    [[ -z $(ip -6 route show default dev "$uplink") ]]
    if [[ -e /sys/class/net/$uplink/master ]]; then
        [[ $(basename "$(readlink -f "/sys/class/net/$uplink/master")") == "${bridges[index]}" ]]
    fi
    printf -v pf '/sys/bus/pci/devices/facb:00:%02x.0' "$index"
    if [[ -e /sys/module/kubevirtci_e1000 ]]; then
        [[ $(cat "$pf/vendor") == 0xe1a5 && $(cat "$pf/device") == 0x1000 ]]
        [[ $(cat "$pf/numa_node") == "${nodes[index]}" ]]
        [[ $(readlink -f "/sys/class/net/sriov$index/device") == "$(readlink -f "$pf")" ]]
        # Preflight must not reboot workers with allocations on any PF.
        if $check; then [[ $(cat "$pf/sriov_numvfs") == 0 ]]; fi
    else
        [[ ! -e $pf && ! -e /sys/class/net/sriov$index ]]
    fi
done
if $check; then exit 0; fi
[[ $(modinfo -F vermagic /opt/software-sriov/kubevirtci_e1000.ko) == "$kernel "* ]]
if [[ ! -e /sys/module/kubevirtci_e1000 ]]; then
    # Refuse an in-use native VFIO driver; never detach physical devices.
    if [[ -e /sys/module/vfio_pci ]]; then modprobe -r vfio_pci; fi
    [[ ! -e /sys/bus/pci/drivers/vfio-pci ]]
    modprobe vfio_iommu_type1
    insmod /opt/software-sriov/kubevirtci_e1000.ko num_vfs=7 pf_nodes=0,1,1
fi
# Policies own each PF's VF count and binding; repeated loads preserve them.
for index in 0 1 2; do
    printf -v pf '/sys/bus/pci/devices/facb:00:%02x.0' "$index"
    [[ $(cat "$pf/vendor") == 0xe1a5 && $(cat "$pf/device") == 0x1000 ]]
    [[ $(cat "$pf/numa_node") == "${nodes[index]}" ]]
    [[ $(readlink -f "/sys/class/net/sriov$index/device") == "$(readlink -f "$pf")" ]]
    bridge=${bridges[index]}
    if [[ ! -e /sys/class/net/$bridge ]]; then ip link add name "$bridge" type bridge; fi
    [[ -d /sys/class/net/$bridge/bridge ]]
    for port in "sriovwire$index" "${uplinks[index]}"; do
        if [[ -e /sys/class/net/$port/master ]]; then
            [[ $(basename "$(readlink -f "/sys/class/net/$port/master")") == "$bridge" ]]
        else
            ip link set "$port" master "$bridge"
        fi
        ip link set "$port" mtu 9000 up
    done
    ip link set "$bridge" type bridge mcast_snooping 0
    ip link set "$bridge" up
    ip link set "sriov$index" up
done
echo "Software SR-IOV loaded: $(hostname), $kernel, PF NUMA nodes 0/1/1"
