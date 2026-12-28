# Runtime Dependencies

The SR-IOV Network Operator components call a small set of external binaries at runtime.
This page lists the binaries the nodes must provide.

Everything else the components do (sysfs reads and writes, netlink, OVSDB, talking to the
Kubernetes API server) happens in-process through Go libraries and requires no external
binaries.

## How the config daemon runs commands

In the default (container) mode the config daemon runs as a privileged DaemonSet pod with
the host filesystem mounted at `/host`. The binaries listed below are executed inside a
chroot on the host file system: the daemon either chroots its own process into `/host` or
spawns `/bin/sh -c "chroot /host <command>"`, so they are taken from the **node's root
filesystem**.

In systemd mode (`SriovOperatorConfig` `spec.configurationMode: systemd`) the node's
`sriov-config.service` runs the config daemon binary directly on the node at boot, where
the same binaries are taken from the node as well. On OpenStack nodes without a
checkpoint, the service also runs `blkid`, `mount` and `umount` on the node to read the
config drive (`blkid` only when `/dev/disk/by-label/config-2` does not exist), falling
back to the OpenStack metadata service when the config drive cannot be read.

## Config daemon: binaries required on the host

| Binary | Used for |
|--------|----------|
| `modprobe`, `lsmod` | loading and checking kernel modules (`tun`, `vhost_net`, `vfio_pci`, the RDMA stack) |
| `udevadm` | reloads and re-triggers udev rules after VF configuration, waits for udev events to settle |
| `bash` | runs the udev helper scripts the daemon copies onto the host (`switchdev-vf-link-name.sh`, `disable-nm-sriov.sh`, which also uses `readlink`) |
| `ovs-vsctl`, `tr`, `xargs` | switchdev on Kubernetes: the drop-in the daemon installs into the host's `ovs-vswitchd.service` runs these (through `bash`) at service start |
| `systemctl` | checks and re-enables systemd services (OVS hardware offload, systemd mode) |
| `systemd-run`, `systemctl`, `reboot` | reboots the node through a transient systemd unit after a configuration that requires a reboot |
| `grubby` or `rpm-ostree` | persists kernel arguments (`kargs.sh`); on ostree-booted hosts `rpm-ostree` is required, elsewhere a missing `grubby` is logged and the kernel arguments are assumed to be set; on Ubuntu the script exits without changing anything, so kernel arguments must be managed separately |
| `cat`, `grep`, `test`, `which` | used by `kargs.sh` while inspecting the host |

## Operator, webhook and config cleanup

The operator, the webhook and the config cleanup job invoke no external binaries; they only
talk to the Kubernetes API server.
