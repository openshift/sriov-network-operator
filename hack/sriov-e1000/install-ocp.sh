#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Build the vendored module with OCP's DTK and load it before kubelet on workers.
set +x
set -Eeuo pipefail
source_dir=$(dirname "$(realpath "$0")")
work=$1 network=$2 domain=$3 workers=$4
ns=software-sriov-build
pod=software-sriov-build
mc=99-worker-software-sriov
fail() { echo "ERROR: $*" >&2; exit 1; }
[[ $workers =~ ^[0-9]+$ && $workers -ge 3 && $workers -le 256 ]]
mkdir -p "$work"
chmod 700 "$work"
: > "$work/targets.tsv"
for ((num=0; num<workers; num++)); do
    printf '%s-worker-%s.%s 52:54:00:fb:%02x:02\n' "$network" "$num" "$domain" "$num" >> "$work/targets.tsv"
done
oc get nodes -o json > "$work/nodes.json"
kernel=$(python3 - "$work/targets.tsv" "$work/nodes.json" <<'PY'
import json, re, sys
rows = [line.split() for line in open(sys.argv[1])]
nodes = json.load(open(sys.argv[2]))['items']
workers = {n['metadata']['name'] for n in nodes
           if 'node-role.kubernetes.io/worker' in n['metadata']['labels']
           and not {'node-role.kubernetes.io/master', 'node-role.kubernetes.io/control-plane'} & n['metadata']['labels'].keys()}
assert rows and all(len(r) == 2 for r in rows), 'Need hostname MAC rows'
assert len({r[0] for r in rows}) == len(rows), 'Duplicate workers'
assert {r[0] for r in rows} == workers, 'Targets must cover exactly the worker-only nodes'
for node, mac in rows:
    assert re.fullmatch(r'[a-zA-Z0-9][a-zA-Z0-9.-]*', node), 'Invalid hostname'
    assert re.fullmatch(r'(?:[0-9a-f]{2}:){5}[0-9a-f]{2}', mac), 'Invalid wire MAC'
kernels = {n['status']['nodeInfo']['kernelVersion'] for n in nodes if n['metadata']['name'] in workers}
assert len(kernels) == 1, 'Workers must run the same kernel for this image'
kernel = kernels.pop()
assert re.fullmatch(r'[a-zA-Z0-9_.+-]+', kernel), 'Invalid kernel release'
print(kernel)
PY
)
printf '%s\n' "$kernel" > "$work/kernel"
read -r build_node _ < "$work/targets.tsv"
while read -r node mac; do
    virsh --connect qemu:///system dumpxml "${node%%.*}" > "$work/$node.xml"
    python3 - "$work/$node.xml" "$network" "$mac" <<'PY'
import sys, xml.etree.ElementTree as E
path, network, mac = sys.argv[1:]
x = E.parse(path).getroot()
assert not x.findall('./devices/hostdev') and not x.findall('./devices/interface[@type="hostdev"]'), 'PCI passthrough is unsupported'
for suffix in ('02', '03', '04'):
    wire_mac = mac[:-2] + suffix
    nics = [n for n in x.findall('./devices/interface') if n.find('mac').get('address') == wire_mac]
    assert len(nics) == 1, 'Wire MAC must identify exactly one NIC'
    n = nics[0]
    assert n.find('model').get('type') == 'virtio', 'The test wire must use virtio'
    assert n.find('source').get('network') == network, 'The wire must use the dedicated test network'
print('Attested test wire:', x.findtext('name'), mac)
PY
done < "$work/targets.tsv"
oc create namespace "$ns" --dry-run=client -o yaml | oc apply -f -
oc label namespace "$ns" pod-security.kubernetes.io/enforce=privileged --overwrite
for attempt in {1..24}; do
    if oc get serviceaccount default -n "$ns" >/dev/null 2>&1; then break; fi
    ((attempt < 24)) || fail "Timed out waiting for $ns/default service account"
    sleep 5
done
host() {
    local node=$1 log="$work/host-$1.log"
    local input=(-I)
    shift
    if [[ ${1:-} == --stdin ]]; then input=(); shift; fi
    # oc debug does not propagate the command's exit status: require the marker.
    # shellcheck disable=SC2016
    timeout 180 oc debug -q -T "${input[@]}" "node/$node" --to-namespace="$ns" \
        -- chroot /host bash -ceu '"$@"; echo SOFTWARE_SRIOV_HOST_OK' -- "$@" | tee "$log"
    [[ $(tail -n 1 "$log") == SOFTWARE_SRIOV_HOST_OK ]] || fail "Node command failed on $node; see $log"
}
while read -r node mac; do
    host "$node" --stdin bash -s -- --check "$mac" "$kernel" < "$source_dir/ocp/load-driver.sh"
done < "$work/targets.tsv"

toolkit_tag=latest
if [[ $kernel == *.el10[._]* ]]; then toolkit_tag=latest-rhel-10; fi
toolkit=$(oc get is -n openshift driver-toolkit -o json | jq -r --arg tag "$toolkit_tag" '
    .status.tags[] | select(.tag == $tag) | .items[0].dockerImageReference')
[[ $toolkit == *@sha256:* ]] || fail "No DTK digest for $toolkit_tag and worker kernel $kernel"
registry=$(oc get route -n openshift-image-registry default-route -o jsonpath='{.spec.host}')
[[ $registry =~ ^[a-zA-Z0-9.-]+$ ]] || fail 'Internal registry route is unavailable'
for account in software-builder software-loader; do
    oc create serviceaccount "$account" -n "$ns" --dry-run=client -o yaml | oc apply -f -
done
oc create rolebinding software-builder-privileged -n "$ns" --clusterrole=system:openshift:scc:privileged --serviceaccount="$ns:software-builder" --dry-run=client -o yaml | oc apply -f -
oc create rolebinding software-builder-push -n "$ns" --clusterrole=system:image-builder --serviceaccount="$ns:software-builder" --dry-run=client -o yaml | oc apply -f -
oc create rolebinding software-loader-pull -n "$ns" --clusterrole=system:image-puller --serviceaccount="$ns:software-loader" --dry-run=client -o yaml | oc apply -f -
# Registry credentials remain in Secrets and transient, private build artifacts.
oc get secret pull-secret -n openshift-config -o json | python3 -c '
import json,sys
s=json.load(sys.stdin); s["metadata"]={"name":"registry-pull","namespace":"software-sriov-build"}; s.pop("immutable",None)
json.dump(s,sys.stdout)' | oc apply -f -
oc get secret router-ca -n openshift-ingress-operator -o jsonpath='{.data.tls\.crt}' | base64 -d > "$work/ca.crt"
oc create secret generic registry-ca -n "$ns" --from-file="$work/ca.crt" --dry-run=client -o yaml | oc apply -f -
oc delete pod "$pod" -n "$ns" --ignore-not-found --wait=true --timeout=120s
cat <<POD | oc apply -f -
apiVersion: v1
kind: Pod
metadata:
  name: $pod
  namespace: $ns
spec:
  serviceAccountName: software-builder
  restartPolicy: Never
  nodeSelector:
    kubernetes.io/hostname: $build_node
  containers:
  - name: podman
    image: quay.io/podman/stable:v5.8
    command: [sleep, infinity]
    securityContext:
      privileged: true
    volumeMounts:
    - {name: pull, mountPath: /auth, readOnly: true}
    - {name: ca, mountPath: /certs, readOnly: true}
    - {name: storage, mountPath: /var/lib/containers}
  volumes:
  - name: pull
    secret: {secretName: registry-pull}
  - name: ca
    secret: {secretName: registry-ca}
  - name: storage
    hostPath:
      path: /var/lib/software-sriov-build
      type: DirectoryOrCreate
POD
oc wait -n "$ns" "pod/$pod" --for=condition=Ready --timeout=300s
mkdir -p "$work/context/module"
cp "$source_dir"/module/*.[ch] "$source_dir/module/Makefile" "$work/context/module/"
cp "$source_dir/ocp/Containerfile" "$source_dir/ocp/load-driver.sh" "$work/context/"
revision=$(git -C "$source_dir" rev-parse --short=12 HEAD)
tag="$registry/$ns/software-sriov:$kernel-$revision-$(date -u +%Y%m%d%H%M%S)"
tar -C "$work/context" -cf - . | oc exec -i -n "$ns" "$pod" -- bash -c 'mkdir -p /build; tar -C /build -xf -'
# shellcheck disable=SC2016
timeout 1800 oc exec -n "$ns" "$pod" -- bash -ceu '
    printf "%s" "$(cat /var/run/secrets/kubernetes.io/serviceaccount/token)" |
        podman --storage-driver=overlay login --cert-dir=/certs --authfile=/tmp/push-auth.json --username=serviceaccount --password-stdin "$3"
    podman --storage-driver=overlay build --authfile=/auth/.dockerconfigjson --build-arg="DTK=$1" --build-arg="KERNEL=$2" -t "$4" /build
    podman --storage-driver=overlay push --cert-dir=/certs --authfile=/tmp/push-auth.json --digestfile=/tmp/driver-digest "$4"
' -- "$toolkit" "$kernel" "$registry" "$tag" 2>&1 | tee "$work/build.log"
digest=$(oc exec -n "$ns" "$pod" -- cat /tmp/driver-digest)
[[ $digest =~ ^sha256:[0-9a-f]{64}$ ]] || fail 'Missing pushed image digest'
image="$registry/$ns/software-sriov@$digest"
printf '%s\n' "$image" > "$work/image"
printf '%s\n' "$toolkit" > "$work/toolkit"

# Preserve the existing loader credential/cache flow. Boot uses the cached
# digest and must not depend on the cluster registry or network being ready.
trap 'rm -f "$work/pull-auth.json"' EXIT
cat <<TOKEN | oc apply -f -
apiVersion: v1
kind: Secret
metadata:
  name: software-loader-token
  namespace: $ns
  annotations:
    kubernetes.io/service-account.name: software-loader
type: kubernetes.io/service-account-token
TOKEN
encoded_token=
for attempt in {1..30}; do
    encoded_token=$(oc get secret software-loader-token -n "$ns" -o jsonpath='{.data.token}')
    [[ -z $encoded_token ]] || break
    sleep 2
done
[[ -n $encoded_token ]] || fail 'Loader registry credential is unavailable'
oc get secret software-loader-token -n "$ns" -o json | python3 -c '
import base64,json,sys
token=base64.b64decode(json.load(sys.stdin)["data"]["token"]).decode()
claims=json.loads(base64.urlsafe_b64decode(token.split(".")[1]+"==="))
assert "exp" not in claims, "Boot credential must not expire"
auth=base64.b64encode(("serviceaccount:"+token).encode()).decode()
json.dump({"auths":{sys.argv[1]:{"auth":auth}}},sys.stdout)
' "$registry" > "$work/pull-auth.json"
chmod 600 "$work/pull-auth.json"
while read -r node mac; do
    # shellcheck disable=SC2016
    tar -C "$work" -cf - ca.crt pull-auth.json | host "$node" --stdin bash -ceu '
        tmp=$(mktemp -d /var/tmp/software-sriov-prefetch.XXXXXX)
        trap '\''rm -rf "$tmp"'\'' EXIT
        tar -xf - -C "$tmp"
        podman pull --authfile="$tmp/pull-auth.json" --cert-dir="$tmp" "$1"
    ' -- "$image"
done < "$work/targets.tsv"
python3 "$source_dir/ocp/machineconfig.py" "$work" "$mc" > "$work/machineconfig.json"
chmod 600 "$work/machineconfig.json"
previous_pool=$(oc get mcp worker -o jsonpath='{.spec.configuration.name}')
oc get mc "$mc" --ignore-not-found -o json > "$work/previous-machineconfig.json"
chmod 600 "$work/previous-machineconfig.json"
changed=$(python3 - "$work/previous-machineconfig.json" "$work/machineconfig.json" <<'PY'
import json, pathlib, sys
old=pathlib.Path(sys.argv[1]).read_text().strip()
print('yes' if not old or json.loads(old)['spec'] != json.load(open(sys.argv[2]))['spec'] else 'no')
PY
)
oc apply -f "$work/machineconfig.json"
for attempt in {1..240}; do
    oc get mcp worker -o json > "$work/pool.json"
    if python3 - "$work/pool.json" "$mc" "$previous_pool" "$changed" <<'PY'
import json, sys
p=json.load(open(sys.argv[1]))
included=any(s['name']==sys.argv[2] for s in p['status']['configuration']['source'])
rendered=p['status']['configuration']['name'] == p['spec']['configuration']['name']
changed=sys.argv[4]=='no' or p['spec']['configuration']['name'] != sys.argv[3]
conditions={c['type']:c['status'] for c in p['status']['conditions']}
sys.exit(0 if included and rendered and changed and conditions.get('Updated')=='True' and conditions.get('Updating')=='False' and conditions.get('Degraded')=='False' and p['status']['updatedMachineCount']==p['status']['machineCount'] else 1)
PY
    then break; fi
    ((attempt < 240)) || fail 'Worker MachineConfig rollout timed out'
    echo "Waiting for software SR-IOV worker rollout ($attempt/240)"
    sleep 10
done
rm -f "$work/pull-auth.json"
while read -r node mac; do
    host "$node" --stdin bash -s -- "$mac" < "$source_dir/ocp/verify.sh"
done < "$work/targets.tsv"
oc get nodes
oc get mcp
echo "Artifacts: $work (machineconfig.json contains a registry pull credential; keep private)"
