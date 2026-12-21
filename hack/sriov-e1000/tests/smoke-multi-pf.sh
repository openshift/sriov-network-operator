#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Destructive: disposable VM, module freshly loaded with pf_nodes=0,1,1.
set -Eeuo pipefail
pfs=()
for index in 0 1 2; do
    printf -v pf '/sys/bus/pci/devices/facb:00:%02x.0' "$index"
    pfs+=("$pf")
    [[ $(cat "$pf/sriov_numvfs") == 0 ]]
    echo 2 > "$pf/sriov_numvfs"
    ip link set "sriov$index" up
    for i in 0 1; do
        vf=$(readlink -f "$pf/virtfn$i")
        expected_node=1
        ((index != 0)) || expected_node=0
        [[ $(cat "$vf/numa_node") == "$expected_node" ]]
        name=$(basename "$vf"/net/*)
        ip netns add "pf${index}vf$i"
        ip link set "$name" netns "pf${index}vf$i"
        ip -n "pf${index}vf$i" link set "$name" name eth0
        ip -n "pf${index}vf$i" link set eth0 up
        ip -n "pf${index}vf$i" link set lo up
        # Overlapping subnets exercise independent datapaths.
        ip -n "pf${index}vf$i" addr add "198.18.0.$((i+1))/24" dev eth0
    done
done
ping_pf() { ip netns exec "pf${1}vf0" ping -c 2 -W 1 198.18.0.2; }
for index in 0 1 2; do ping_pf "$index"; done
ip link set sriov0 vf 0 vlan 17
if ping_pf 0; then echo 'VLAN isolation failed' >&2; exit 1; fi
ping_pf 1
ping_pf 2
[[ $(ip -d link show sriov1) != *'vlan 17'* ]]
ip link set sriov0 vf 1 vlan 17
ping_pf 0
for i in 0 1; do ip link set sriov0 vf "$i" vlan 0; done

# Identical TC priorities/handles on distinct PFs must not collide. Changing
# mode/VF count on a neighboring PF must not remove another PF's flows.
for index in 0 1; do
    printf -v bdf 'facb:00:%02x.0' "$index"
    devlink dev eswitch set "pci/$bdf" mode switchdev
    for i in 0 1; do
        rep="sriov${index}rep$i"
        ((index != 0)) || rep="sriovrep$i"
        peer="sriov${index}rep$((1-i))"
        ((index != 0)) || peer="sriovrep$((1-i))"
        ip link set "$rep" up
        tc qdisc add dev "$rep" clsact
        tc filter add dev "$rep" ingress pref 1 handle 1 protocol all flower skip_sw \
            action mirred egress redirect dev "$peer"
    done
    ping_pf "$index"
done
ping_pf 0
ping_pf 1
ping_pf 2
for rep in sriovrep0 sriov1rep0; do
    stats=$(tc -s filter show dev "$rep" ingress)
    [[ $stats == *in_hw* && $stats =~ Sent\ hardware\ [1-9][0-9]*\ bytes ]]
done
# Dropping on PF0 must not alter the same-priority rule on PF1.
tc filter replace dev sriovrep0 ingress pref 1 handle 1 protocol all flower skip_sw action drop
if ping_pf 0; then echo 'PF0 drop rule failed' >&2; exit 1; fi
ping_pf 1
for i in 0 1; do ip netns del "pf0vf$i"; done
echo 0 > "${pfs[0]}/sriov_numvfs"
ping_pf 1

# VFIO and native VF slots are independent even when the VF indices match.
vf=$(readlink -f "${pfs[2]}/virtfn0")
bdf=$(basename "$vf")
echo "$bdf" > "$vf/driver/unbind"
echo vfio-pci > "$vf/driver_override"
echo "$bdf" > /sys/bus/pci/drivers/vfio-pci/bind
[[ -d $vf/vfio-dev && -e $vf/iommu_group ]]
ping_pf 1
echo "$bdf" > "$vf/driver/unbind"
echo '' > "$vf/driver_override"
echo "$bdf" > /sys/bus/pci/drivers_probe
[[ $(basename "$(readlink -f "$vf/driver")") == kubevirtci-e1000-vf ]]
for index in 1 2; do
    for i in 0 1; do ip netns del "pf${index}vf$i"; done
    echo 0 > "${pfs[index]}/sriov_numvfs"
done
rmmod kubevirtci_e1000
for pf in "${pfs[@]}"; do [[ ! -e $pf ]]; done
# Omitted pf_nodes keeps the original one-PF numa_node parameter contract.
insmod /opt/software-sriov/kubevirtci_e1000.ko numa_node=1
[[ $(cat "${pfs[0]}/numa_node") == 1 ]]
[[ ! -e ${pfs[1]} && ! -e ${pfs[2]} ]]
[[ ! -e /sys/class/net/sriov1 && ! -e /sys/class/net/sriovwire1 ]]
rmmod kubevirtci_e1000
echo SOFTWARE_SRIOV_MULTI_PF_SMOKE_PASS
