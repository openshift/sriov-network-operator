#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run as root in a disposable VM with the kernel-matched module loaded.
set -euo pipefail
pf=/sys/bus/pci/devices/facb:00:00.0
[[ -e $pf/sriov_numvfs && $(cat "$pf/sriov_numvfs") == 0 ]]
echo 2 > "$pf/sriov_numvfs"
ip link set sriov0 up
for i in 0 1; do
    vf=$(readlink -f "$pf/virtfn$i")
    [[ $(basename "$(readlink -f "$vf/driver")") == kubevirtci-e1000-vf ]]
    name=$(basename "$vf"/net/*)
    ip netns add "vf$i"
    ip link set "$name" netns "vf$i"
    ip -n "vf$i" link set "$name" name eth0
    ip -n "vf$i" link set eth0 up
    ip -n "vf$i" link set lo up
    ip -n "vf$i" addr add "198.18.0.$((i+1))/24" dev eth0
done
ping_peer() { ip netns exec vf0 ping -c 2 -W 1 198.18.0.2; }
ping_peer
ip netns exec vf1 ping -c 2 -W 1 198.18.0.1
ip link set sriov0 vf 0 vlan 10 qos 2
[[ $(ip -d link show sriov0) == *'qos 2'* ]]
ip link set sriov0 vf 1 vlan 20
if ping_peer; then echo 'VLAN isolation failed' >&2; exit 1; fi
ip link set sriov0 vf 1 vlan 10
ping_peer
ip link set sriov0 vf 1 state disable
if ping_peer; then echo 'Disabled VF still forwards' >&2; exit 1; fi
ip link set sriov0 vf 1 state auto
ip link set sriov0 vf 0 vlan 0
ip link set sriov0 vf 1 vlan 0
ping_peer
ip link set sriov0 vf 0 spoofchk on trust off
[[ $(ip -d link show sriov0) == *'spoof checking on'* ]]
ip link set sriov0 vf 0 spoofchk off trust on
[[ $(ip -d link show sriov0) == *'trust on'* ]]

# A separate software wire connects external traffic without enslaving the PF.
ip netns add remote
ip link add extwire type veth peer name remote0
ip link set remote0 netns remote
ip -n remote link set remote0 up
ip -n remote link set lo up
ip -n remote addr add 198.18.0.3/24 dev remote0
ip link add wirebridge type bridge
ip link set wirebridge type bridge mcast_snooping 0
ip link set sriovwire0 master wirebridge
ip link set extwire master wirebridge
ip link set sriovwire0 up
ip link set extwire up
ip link set wirebridge up
ip netns exec vf0 ping -c 2 -W 1 198.18.0.3
ip netns exec remote ping -c 2 -W 1 198.18.0.1

# Mode changes must preserve the VFs, and all packets must pass through reps.
devlink dev eswitch set pci/facb:00:00.0 mode switchdev
devlink -j port show
ip link add smoke type bridge
for i in 0 1; do
    ip link set "sriovrep$i" master smoke
    ip link set "sriovrep$i" up
    tc qdisc add dev "sriovrep$i" clsact
done
ip link set smoke up
ping_peer
for i in 0 1; do
    j=$((1-i))
    src=$(ip netns exec "vf$i" cat /sys/class/net/eth0/address)
    dst=$(ip netns exec "vf$j" cat /sys/class/net/eth0/address)
    tc filter add dev "sriovrep$i" ingress protocol ip pref 1 flower skip_sw \
        src_mac "$src" dst_mac "$dst" action mirred egress redirect dev "sriovrep$j"
done
ping_peer
ip netns exec vf1 ping -c 2 -W 1 198.18.0.1
for i in 0 1; do
    stats=$(tc -s filter show dev "sriovrep$i" ingress)
    echo "$stats"
    [[ $stats == *in_hw* ]]
    [[ $stats =~ Sent\ [1-9][0-9]*\ bytes\ [1-9][0-9]*\ pkt ]]
    tc qdisc del dev "sriovrep$i" clsact
    ip link set "sriovrep$i" nomaster
done
ip link del smoke
if command -v ovs-vswitchd >/dev/null; then
    mkdir -p /run/openvswitch
    ovsdb-tool create /run/openvswitch/conf.db "${OVS_SCHEMA:-/usr/share/openvswitch/vswitch.ovsschema}"
    ovsdb-server --remote=punix:/run/openvswitch/db.sock --pidfile --detach --no-chdir /run/openvswitch/conf.db
    ovs-vsctl --no-wait init
    ovs-vsctl --no-wait set Open_vSwitch . other_config:hw-offload=true other_config:tc-policy=none
    ovs-vswitchd --pidfile --detach --no-chdir unix:/run/openvswitch/db.sock --log-file=/tmp/ovs-vswitchd.log
    ovs-vsctl add-br ovs-smoke
    for port in sriovrep0 sriovrep1 sriov0; do
        ovs-vsctl add-port ovs-smoke "$port"
        ip link set "$port" up
   done
    ping_peer
    ip netns exec vf0 ping -c 2 -W 1 198.18.0.3
    ip netns exec remote ping -c 2 -W 1 198.18.0.1
    ip netns exec vf0 ping -c 10 -i 0.2 -W 1 198.18.0.2
    ovs-appctl dpctl/dump-flows --names type=offloaded
    stats=$(tc -s filter show dev sriovrep0 ingress)
    echo "$stats"
    [[ $stats == *in_hw* && $stats =~ Sent\ hardware\ [1-9][0-9]*\ bytes ]]
    ovs-vsctl del-br ovs-smoke
    ovs-appctl -t ovs-vswitchd exit
    ovs-appctl -t ovsdb-server exit
fi
devlink dev eswitch set pci/facb:00:00.0 mode legacy
ping_peer
for i in 0 1; do ip netns del "vf$i";done

# Mixed policies must bind selected VFs to VFIO and return them to native mode.
vf=$(readlink -f "$pf/virtfn0")
bdf=$(basename "$vf")
echo "$bdf" > "$vf/driver/unbind"
echo vfio-pci > "$vf/driver_override"
echo "$bdf" > /sys/bus/pci/drivers/vfio-pci/bind
[[ -d $vf/vfio-dev && -e $vf/iommu_group ]]
[[ $(cat "$vf/iommu_group/name") == kubevirtci-e1000 ]]
echo "$bdf" > "$vf/driver/unbind"
echo '' > "$vf/driver_override"
echo "$bdf" > /sys/bus/pci/drivers_probe
[[ $(basename "$(readlink -f "$vf/driver")") == kubevirtci-e1000-vf ]]
# Repeated VF creation/removal in switchdev catches stale ports and references.
for i in 1 2 3; do
    echo 0 > "$pf/sriov_numvfs"
    devlink dev eswitch set pci/facb:00:00.0 mode switchdev
    echo 2 > "$pf/sriov_numvfs"
    [[ -e /sys/class/net/sriovrep1 ]]
    echo 0 > "$pf/sriov_numvfs"
    [[ ! -e /sys/class/net/sriovrep0 ]]
    devlink dev eswitch set pci/facb:00:00.0 mode legacy
done
rmmod kubevirtci_e1000
[[ ! -e $pf ]]
echo SOFTWARE_SRIOV_SMOKE_PASS
