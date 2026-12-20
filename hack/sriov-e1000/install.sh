#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Install on a dedicated software-SR-IOV node. No kernel or QEMU patching.
set -euo pipefail

source_dir=$(dirname "$(realpath "$0")")
vfs_count=${VFS_COUNT:-7}
[[ $(id -u) == 0 && $(uname -m) == x86_64 && $vfs_count =~ ^[1-7]$ ]]
if [[ -e /sys/module/kubevirtci_e1000 ]]; then
    echo 'Software SR-IOV is already loaded; use a fresh node to install a new build' >&2
    exit 1
fi
if [[ -e /sys/class/net/sriov0 ]]; then
    echo 'sriov0 already exists; use a provider built without the old emulated PF' >&2
    exit 1
fi
if [[ -e /sys/module/vfio_pci ]]; then
    # rmmod refuses in-use drivers. Never detach physical devices to make room.
    modprobe -r vfio_pci
fi
if [[ -e /sys/bus/pci/drivers/vfio-pci ]]; then
    echo 'The vfio-pci driver name is already owned by another module' >&2
    exit 1
fi

kernel_release=$(uname -r)
kernel_build=/lib/modules/$kernel_release/build
if [[ ! -f $kernel_build/Makefile ]] || ! command -v gcc >/dev/null ||
    ! command -v make >/dev/null || [[ ! -f /usr/include/libelf.h ]]; then
    dnf -y install "kernel-devel-$kernel_release" gcc make elfutils-libelf-devel
fi
[[ -f $kernel_build/Makefile ]]
build_dir=$(mktemp -d /tmp/kubevirtci-e1000-build.XXXXXX)
trap 'rm -rf "$build_dir"' EXIT
cp "$source_dir/module/Makefile" "$source_dir/module/"*.c \
    "$source_dir/module/"*.h "$build_dir/"
make -C "$build_dir" KDIR="$kernel_build" -j2
install -D -m 0644 "$build_dir/kubevirtci_e1000.ko" \
    "/lib/modules/$kernel_release/extra/kubevirtci_e1000.ko"
depmod -a "$kernel_release"
install -D -m 0755 "$source_dir/setup_vfs.sh" \
    /usr/local/libexec/kubevirtci-e1000-setup

# Unmodified CNI/libvirt use this driver name. Keep their modprobe requests
# on the software backend; the native vfio_pci module must not claim the name.
cat > /etc/modprobe.d/kubevirtci-e1000.conf <<'EOF'
blacklist vfio_pci
install vfio-pci /sbin/modprobe kubevirtci_e1000
EOF
cat > /etc/systemd/system/kubevirtci-e1000.service <<EOF
[Unit]
Description=KubeVirtCI software SR-IOV Ethernet devices
After=systemd-modules-load.service
Before=kubelet.service

[Service]
Type=oneshot
RemainAfterExit=yes
Environment=VFS_COUNT=$vfs_count
ExecStart=/usr/local/libexec/kubevirtci-e1000-setup

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload
systemctl enable --now kubevirtci-e1000.service
[[ $(cat /sys/class/net/sriov0/device/sriov_numvfs) == "$vfs_count" ]]
