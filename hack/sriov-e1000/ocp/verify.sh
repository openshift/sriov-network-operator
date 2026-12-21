#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Verify a freshly rebooted, unused worker before handing it to conformance.
set -Eeuo pipefail
mac=$1
systemctl is-active software-sriov.service
loaded=$(systemctl show software-sriov.service -p ExecMainExitTimestampMonotonic --value)
ovs=$(systemctl show ovs-vswitchd.service -p ExecMainStartTimestampMonotonic --value)
kubelet=$(systemctl show kubelet.service -p ExecMainStartTimestampMonotonic --value)
((loaded > 0 && ovs > loaded && kubelet > loaded))
# Verify every PF independently, restoring zero VFs and legacy mode each time.
verify_pf() (
index=$1 node=$2 wire_mac=$3 bridge=$4
printf -v pf 'facb:00:%02x.0' "$index"
p=/sys/bus/pci/devices/$pf
[[ $(cat "$p/vendor") == 0xe1a5 && $(cat "$p/device") == 0x1000 ]]
[[ $(cat "$p/numa_node") == "$node" && $(cat "$p/sriov_numvfs") == 0 ]]
[[ $(basename "$(readlink -f "$p/driver")") == kubevirtci-e1000-pf ]]
names=()
for path in /sys/class/net/*; do
    # A Linux bridge can inherit the wire's MAC. Select the attested virtio
    # device, never the bridge or another virtual netdev with the same address.
    if [[ $(cat "$path/address") == "$wire_mac" && -e $path/device/driver &&
          $(basename "$(readlink -f "$path/device/driver")") == virtio_net ]]; then
        names+=("${path##*/}")
    fi
done
[[ ${#names[@]} == 1 ]]
[[ $(basename "$(readlink -f "/sys/class/net/${names[0]}/master")") == "$bridge" ]]
[[ ! -e /run/netns/software-sriov-vf0 && ! -e /run/netns/software-sriov-vf1 ]]
! ovs-vsctl br-exists software-sriov-test
cleanup() {
    ovs-vsctl --if-exists del-br software-sriov-test
    for i in 0 1; do
        if [[ -e /run/netns/software-sriov-vf$i ]]; then ip netns del "software-sriov-vf$i"; fi
    done
    echo 0 > "$p/sriov_numvfs"
    devlink dev eswitch set "pci/$pf" mode legacy
    echo 1 > "$p/sriov_drivers_autoprobe"
}
trap cleanup EXIT
echo 2 > "$p/sriov_numvfs"
devlink dev eswitch set "pci/$pf" mode switchdev
ports=$(devlink -j port show)
r0=$(jq -er --arg p "pci/$pf/1" '.port[$p].netdev' <<< "$ports")
r1=$(jq -er --arg p "pci/$pf/2" '.port[$p].netdev' <<< "$ports")
ovs-vsctl add-br software-sriov-test -- add-port software-sriov-test "$r0" -- add-port software-sriov-test "$r1"
ip link set "$r0" up
ip link set "$r1" up
for i in 0 1; do
    vf=$(readlink -f "$p/virtfn$i")
    [[ $(basename "$(readlink -f "$vf/driver")") == kubevirtci-e1000-vf ]]
    [[ $(cat "$vf/numa_node") == "$node" ]]
    v=$(find "$vf/net" -mindepth 1 -maxdepth 1 -printf '%f\n')
    ip netns add "software-sriov-vf$i"
    ip link set "$v" netns "software-sriov-vf$i"
    ip -n "software-sriov-vf$i" link set lo up
    ip -n "software-sriov-vf$i" link set "$v" up
    ip -n "software-sriov-vf$i" addr add "198.18.0.$((i+1))/24" dev "$v"
done
ip netns exec software-sriov-vf0 ping -c 3 -W 2 198.18.0.2
ip netns exec software-sriov-vf1 ping -c 3 -W 2 198.18.0.1
cleanup
trap - EXIT
[[ $(cat "$p/sriov_numvfs") == 0 && $(cat "$p/sriov_drivers_autoprobe") == 1 ]]
echo "PASS: $(hostname) $pf, NUMA $node, two PCI VFs, representors, OVS, bidirectional ping"
)
verify_pf 0 0 "$mac" sriovwirebr
verify_pf 1 1 "${mac%??}03" sriovwirebr1
verify_pf 2 1 "${mac%??}04" sriovwirebr2
