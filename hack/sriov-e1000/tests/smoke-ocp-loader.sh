#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run in a disposable, two-NUMA-node VM before the module is loaded.
set -Eeuo pipefail
loader=$1 mac=$2
kernel=$(uname -r)
pf=/sys/bus/pci/devices/facb:00:00.0
[[ ! -e $pf && ! -e /sys/module/kubevirtci_e1000 ]]
names=()
for path in /sys/class/net/*; do
    [[ $(cat "$path/address") != "$mac" ]] || names+=("${path##*/}")
done
[[ ${#names[@]} == 1 ]]
wire=${names[0]}
bash "$loader" --check "$mac" "$kernel"
if bash "$loader" --check "$mac" wrong-kernel; then exit 1; fi
if bash "$loader" --check 00:11:22:33:44:55 "$kernel"; then exit 1; fi
ip link set "$wire" up
ip addr add 192.0.2.2/24 dev "$wire"
if bash "$loader" --check "$mac" "$kernel"; then exit 1; fi
ip addr del 192.0.2.2/24 dev "$wire"
ip route add default dev "$wire"
if bash "$loader" --check "$mac" "$kernel"; then exit 1; fi
ip route del default dev "$wire"
ip link add foreign-bridge type bridge
ip link set "$wire" master foreign-bridge
if bash "$loader" --check "$mac" "$kernel"; then exit 1; fi
ip link set "$wire" nomaster
ip link del foreign-bridge
[[ ! -e $pf ]]
bash "$loader" "$mac" "$kernel"
[[ $(cat "$pf/numa_node") == 0 && $(cat "$pf/sriov_numvfs") == 0 ]]
for index in 0 1 2; do
    printf -v other_pf '/sys/bus/pci/devices/facb:00:%02x.0' "$index"
    expected_node=1
    ((index != 0)) || expected_node=0
    [[ $(cat "$other_pf/numa_node") == "$expected_node" ]]
    [[ $(cat "$other_pf/sriov_numvfs") == 0 ]]
    [[ $(readlink -f "/sys/class/net/sriov$index/device") == "$(readlink -f "$other_pf")" ]]
done
for port in "$wire" sriovwire0; do
    [[ $(basename "$(readlink -f "/sys/class/net/$port/master")") == sriovwirebr ]]
done
# Force the bridge-MAC case independently of random software-port addresses.
ip link set sriovwirebr address "$mac"
echo 2 > "$pf/sriov_numvfs"
for i in 0 1; do
    vf=$(readlink -f "$pf/virtfn$i")
    [[ $(cat "$vf/numa_node") == 0 ]]
    [[ $(basename "$(readlink -f "$vf/driver")") == kubevirtci-e1000-vf ]]
done
ip link set sriov0 vf 0 vlan 12
vf=$(readlink -f "$pf/virtfn1")
bdf=$(basename "$vf")
echo "$bdf" > "$vf/driver/unbind"
echo vfio-pci > "$vf/driver_override"
echo "$bdf" > /sys/bus/pci/drivers/vfio-pci/bind
bash "$loader" "$mac" "$kernel"
[[ $(cat "$pf/sriov_numvfs") == 2 ]]
[[ $(basename "$(readlink -f "$vf/driver")") == vfio-pci ]]
[[ $(ip -d link show sriov0) == *'vlan 12'* ]]
# A rebuild must refuse allocated VFs, while repeated runtime loads preserve them.
if bash "$loader" --check "$mac" "$kernel"; then exit 1; fi
[[ $(cat "$pf/sriov_numvfs") == 2 ]]
ip link set sriov0 vf 0 vlan 0
echo 0 > "$pf/sriov_numvfs"
bash "$loader" --check "$mac" "$kernel"
# A live allocation on the last PF must also prevent a rebuild.
echo 1 > /sys/bus/pci/devices/facb:00:02.0/sriov_numvfs
if bash "$loader" --check "$mac" "$kernel"; then exit 1; fi
bash "$loader" "$mac" "$kernel"
[[ $(cat /sys/bus/pci/devices/facb:00:02.0/sriov_numvfs) == 1 ]]
echo 0 > /sys/bus/pci/devices/facb:00:02.0/sriov_numvfs
# Leave the freshly loaded module for the common native/VFIO/switchdev suite.
for index in 0 1 2; do
    bridge=sriovwirebr
    ((index == 0)) || bridge+=$index
    for path in "/sys/class/net/$bridge/brif/"*; do
        ip link set "${path##*/}" nomaster
    done
    ip link del "$bridge"
done
echo OCP_LOADER_SMOKE_PASS
