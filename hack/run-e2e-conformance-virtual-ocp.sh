#!/usr/bin/env bash
set -xeo pipefail

OCP_VERSION=${OCP_VERSION:-5.0.4}
OCP_RELEASE_TYPE=${OCP_RELEASE_TYPE:-stable}
cluster_name=${CLUSTER_NAME:-ocp-virt}
domain_name=lab

api_ip=${API_IP:-192.168.123.253}
virtual_router_id=${VIRTUAL_ROUTER_ID:-253}
registry="default-route-openshift-image-registry.apps.${cluster_name}.${domain_name}"

NUM_OF_WORKERS=${NUM_OF_WORKERS:-3}
total_number_of_nodes=$((1 + NUM_OF_WORKERS))

if [ "$NUM_OF_WORKERS" -lt 3 ] || [ "$NUM_OF_WORKERS" -gt 256 ]; then
    echo "Number of workers must be between 3 and 256"
    exit 1
fi

here="$(dirname "$(readlink --canonicalize "${BASH_SOURCE[0]}")")"
root="$(readlink --canonicalize "$here/..")"

source "$here/run-e2e-conformance-common"

SOFTWARE_SRIOV_DIR="$here/sriov-e1000"
SOFTWARE_SRIOV_WORKDIR=$(mktemp -d /tmp/software-sriov-ocp.XXXXXX)
export CLUSTER_HAS_SOFTWARE_SRIOV=true
export SRIOV_NODE_AND_DEVICE_NAME_FILTER="^.*:sriov[02]$"

check_requirements() {
  for cmd in kcli virsh podman make go jq base64 tar oc kubectl python3 timeout git; do
    if ! command -v "$cmd" &> /dev/null; then
      echo "$cmd is not available"
      exit 1
    fi
  done
  return 0
}

echo "## checking requirements"
check_requirements
echo "## delete existing cluster name $cluster_name"
kcli delete cluster $cluster_name -y
kcli delete network $cluster_name -y

function cleanup {
  kcli delete cluster $cluster_name -y
  kcli delete network $cluster_name -y
  sudo rm -f /etc/containers/registries.conf.d/003-${cluster_name}.conf
}

if [ -z $SKIP_DELETE ]; then
  trap cleanup EXIT
fi

kcli create network -c 192.168.123.0/24 ocp
kcli create network -c 192.168.${virtual_router_id}.0/24 --nodhcp -i $cluster_name

cat <<EOF > ./${cluster_name}-plan.yaml
version: $OCP_RELEASE_TYPE
tag: $OCP_VERSION
ctlplane_memory: 32768
worker_memory: 8192
pool: default
disk_size: 50
network: ocp
api_ip: $api_ip
virtual_router_id: $virtual_router_id
domain: $domain_name
ctlplanes: 1
workers: $NUM_OF_WORKERS
machine: q35
network_type: OVNKubernetes
pull_secret: $HOME/openshift_pull.json
vmrules:
EOF

# The module supplies all test PFs/VFs; virtio carries management and wire traffic.
for ((num=0; num<NUM_OF_WORKERS; num++)); do
  printf -v uplink_mac '52:54:00:fb:%02x:02' "$num"
  printf -v switchdev_mac '52:54:00:fb:%02x:03' "$num"
  printf -v extra_mac '52:54:00:fb:%02x:04' "$num"
  cat <<EOF >> ./${cluster_name}-plan.yaml
  - $cluster_name-worker-$num$:
      nets:
        - name: ocp
          type: virtio
          numa: 0
        - name: $cluster_name
          type: virtio
          mac: $uplink_mac
          noconf: true
          numa: 0
        - name: $cluster_name
          type: virtio
          mac: $switchdev_mac
          noconf: true
          numa: 1
        - name: $cluster_name
          type: virtio
          mac: $extra_mac
          noconf: true
          numa: 1
      numcpus: 6
      numa:
        - id: 0
          vcpus: 0,2,4
          memory: 4096
        - id: 1
          vcpus: 1,3,5
          memory: 4096

EOF
done

kcli create cluster openshift --paramfile ./${cluster_name}-plan.yaml $cluster_name

export KUBECONFIG=$HOME/.kcli/clusters/$cluster_name/auth/kubeconfig
export PATH=$PWD:$PATH

# w/a for the registry pull
kubectl create clusterrolebinding authenticated-registry-viewer --clusterrole registry-viewer --group system:unauthenticated

ATTEMPTS=0
MAX_ATTEMPTS=72
ready=false
sleep_time=10

until $ready || [ $ATTEMPTS -eq $MAX_ATTEMPTS ]
do
    echo "waiting for cluster to be ready"
    if kubectl get nodes -o json | jq -e --argjson count "$total_number_of_nodes" '
      (.items | length) == $count and all(.items[]; any(.status.conditions[]; .type == "Ready" and .status == "True"))' >/dev/null; then
        echo "cluster is ready"
        ready=true
    else
        echo "cluster is not ready yet"
        sleep $sleep_time
    fi
    ATTEMPTS=$((ATTEMPTS+1))
done

if ! $ready; then
    echo "Timed out waiting for cluster to be ready"
    kubectl get nodes
    exit 1
fi

# TODO: Remove this workaround once the CI payload's CNO grants Multus DRA read access.
# Bind a separate role to the subjects CNO uses for Multus in this cluster.
multus_subjects=$(kubectl get clusterrolebinding multus-group multus-non-identity-enabled \
  --ignore-not-found -o json | jq -ce '
    [.items[] | select(.roleRef.kind == "ClusterRole" and .roleRef.name == "multus") | .subjects[]]
    | unique | select(length > 0)')
cat <<EOF | kubectl apply -f -
apiVersion: rbac.authorization.k8s.io/v1
kind: ClusterRole
metadata:
  name: sriov-conformance-multus-dra
rules:
# Match the Multus DRA permissions introduced in https://github.com/k8snetworkplumbingwg/multus-cni/pull/1492
- apiGroups: ["resource.k8s.io"]
  resources: ["resourceclaims", "resourceclaims/status", "resourceslices"]
  verbs: ["get", "list"]
---
apiVersion: rbac.authorization.k8s.io/v1
kind: ClusterRoleBinding
metadata:
  name: sriov-conformance-multus-dra
roleRef:
  apiGroup: rbac.authorization.k8s.io
  kind: ClusterRole
  name: sriov-conformance-multus-dra
subjects: ${multus_subjects}
EOF

echo "## label cluster workers as sriov capable"
for ((num=0; num<NUM_OF_WORKERS; num++))
do
    kubectl label node $cluster_name-worker-$num.$domain_name feature.node.kubernetes.io/network-sriov.capable=true --overwrite
done

if ! grep -qF "$registry" /etc/hosts; then
  echo "adding registry to hosts"
  sudo sed -i "s/${api_ip}/${api_ip} default-route-openshift-image-registry.apps.${cluster_name}.${domain_name}/g" /etc/hosts
fi

# Create performance profile to allocate hugepages
cat <<EOF | oc apply -f -
apiVersion: performance.openshift.io/v1
kind: PerformanceProfile
metadata:
  name: performance
spec:
  cpu:
    isolated: "2-5"
    reserved: "0-1"
  hugepages:
    defaultHugepagesSize: 2M
    pages:
      - count: 16
        size: 2M
  nodeSelector:
    node-role.kubernetes.io/worker: ""
  realTimeKernel:
    enabled: false
EOF

cat <<EOF | oc apply -f -
apiVersion: v1
kind: PersistentVolume
metadata:
  name: registry-pv
spec:
  capacity:
    storage: 60Gi
  volumeMode: Filesystem
  accessModes:
  - ReadWriteMany
  persistentVolumeReclaimPolicy: Delete
  storageClassName: registry-local-storage
  local:
    path: /mnt/
  nodeAffinity:
    required:
      nodeSelectorTerms:
      - matchExpressions:
        - key: kubernetes.io/hostname
          operator: In
          values:
          - ${cluster_name}-ctlplane-0.${domain_name}
---
apiVersion: v1
kind: PersistentVolumeClaim
metadata:
  name: registry-pv-claim
  namespace: openshift-image-registry
spec:
  accessModes:
    - ReadWriteMany
  volumeMode: Filesystem
  resources:
    requests:
      storage: 60Gi
  storageClassName: registry-local-storage
EOF

kubectl patch configs.imageregistry.operator.openshift.io/cluster --patch '{"spec":{"defaultRoute":true,"storage":{"emptyDir": null,"pvc":{"claim":"registry-pv-claim"}},"topologySpreadConstraints":[],"rolloutStrategy":"Recreate","tolerations":[{"effect":"NoSchedule","key":"node-role.kubernetes.io/master","operator":"Exists"},{"effect":"NoSchedule","key":"node-role.kubernetes.io/control-plane","operator":"Exists"}]}}' --type=merge
kubectl patch ingresscontrollers.operator.openshift.io/default -n openshift-ingress-operator --patch '{"spec":{"replicas": 1}}' --type=merge

export ADMISSION_CONTROLLERS_ENABLED=true
export OPERATOR_WEBHOOK_NETWORK_POLICY_PORT=${OPERATOR_WEBHOOK_NETWORK_POLICY_PORT:-"6443"}
export INJECTOR_WEBHOOK_NETWORK_POLICY_PORT=${INJECTOR_WEBHOOK_NETWORK_POLICY_PORT:-"6443"}
export SKIP_VAR_SET=""
export NAMESPACE="openshift-sriov-network-operator"
export OPERATOR_NAMESPACE=$NAMESPACE
export MULTUS_NAMESPACE="openshift-multus"
export OPERATOR_EXEC=kubectl
export CLUSTER_TYPE=openshift
export CNI_BIN_PATH=${CNI_BIN_PATH:-/var/lib/cni/bin}
export DEV_MODE=TRUE
export CLUSTER_HAS_EMULATED_PF=TRUE
export METRICS_EXPORTER_PROMETHEUS_OPERATOR_ENABLED=true
export METRICS_EXPORTER_PROMETHEUS_DEPLOY_RULES=true
export METRICS_EXPORTER_PROMETHEUS_OPERATOR_SERVICE_ACCOUNT=${METRICS_EXPORTER_PROMETHEUS_OPERATOR_SERVICE_ACCOUNT:-"prometheus-k8s"}
export METRICS_EXPORTER_PROMETHEUS_OPERATOR_NAMESPACE=${METRICS_EXPORTER_PROMETHEUS_OPERATOR_NAMESPACE:-"openshift-monitoring"}

export SRIOV_NETWORK_OPERATOR_IMAGE="$registry/$NAMESPACE/sriov-network-operator:latest"
export SRIOV_NETWORK_CONFIG_DAEMON_IMAGE="$registry/$NAMESPACE/sriov-network-config-daemon:latest"
export SRIOV_NETWORK_WEBHOOK_IMAGE="$registry/$NAMESPACE/sriov-network-operator-webhook:latest"

envsubst< deploy/namespace.yaml | kubectl apply -f -

echo "## build operator image"
podman build -t "${SRIOV_NETWORK_OPERATOR_IMAGE}" -f "${root}/Dockerfile" "${root}"

echo "## build daemon image"
podman build -t "${SRIOV_NETWORK_CONFIG_DAEMON_IMAGE}" -f "${root}/Dockerfile.sriov-network-config-daemon" "${root}"

echo "## build webhook image"
podman build -t "${SRIOV_NETWORK_WEBHOOK_IMAGE}" -f "${root}/Dockerfile.webhook" "${root}"

# Keep raw operator JSON out of xtrace; log the standard operator table instead.
get_clusteroperator_readiness() (
  set +x
  kubectl get clusteroperator >&2 || return
  kubectl get clusteroperator -o json | jq -r '[
    ([.items[] | select(any(.status.conditions[]?; .type == "Available" and .status == "True") | not)] | length),
    ([.items[] | select(any(.status.conditions[]?; .type == "Progressing" and .status == "False") | not)] | length)
  ] | @tsv'
)

echo "## wait for the all cluster to be stable"
MAX_RETRIES=30
DELAY_SECONDS=10
retries=0
until [ $retries -ge $MAX_RETRIES ]; do
  # wait for all the openshift cluster operators to be available and not progressing
  if kubectl get nodes >/dev/null 2>&1; then
    if readiness=$(get_clusteroperator_readiness); then
      read -r not_available progressing <<< "$readiness"
      if [ "$not_available" -eq 0 ] && [ "$progressing" -eq 0 ]; then
        break
      fi
      echo "cluster operators are not ready (unavailable=$not_available, progressing=$progressing). Retrying... (Attempt $retries/$MAX_RETRIES)"
    else
      echo "Unable to query cluster operators. Retrying... (Attempt $retries/$MAX_RETRIES)"
    fi
  else
    echo "API not reachable. Retrying... (Attempt $retries/$MAX_RETRIES)"
  fi
  retries=$((retries+1))
  sleep $DELAY_SECONDS
done

if [ $retries -eq $MAX_RETRIES ]; then
  echo "Max retries reached. Exiting..."
  exit 1
fi

master_node_name="${cluster_name}-ctlplane-0.${domain_name}"
echo "## capturing pre-TechPreview master MachineConfig"
MAX_RETRIES=20
DELAY_SECONDS=10
retries=0
pre_techpreview_master_config=""
until [ $retries -ge $MAX_RETRIES ]; do
  pre_techpreview_master_config=$(kubectl get node "${master_node_name}" -o jsonpath='{.metadata.annotations.machineconfiguration\.openshift\.io/currentConfig}' 2>/dev/null || true)
  if [ -n "$pre_techpreview_master_config" ]; then
    break
  fi
  retries=$((retries+1))
  echo "Pre-TechPreview master MachineConfig is not available yet. Retrying... (Attempt $retries/$MAX_RETRIES)"
  sleep $DELAY_SECONDS
done

if [ -z "$pre_techpreview_master_config" ]; then
  echo "Failed to capture pre-TechPreview master MachineConfig. Exiting..."
  exit 1
fi

echo "## enabling TechPreviewNoUpgrade feature set"
kubectl patch featuregate cluster --type merge -p '{"spec":{"featureSet":"TechPreviewNoUpgrade"}}'

# Trigger CRIOCredentialProviderConfig early to avoid a late MCO-driven master reboot
# during the test phase. The CRD is created by the CVO after TechPreview is enabled,
# so we wait for it and then create the resource to force the MCO reboot now
# instead of mid-test.
echo "## waiting for CRIOCredentialProviderConfig CRD and creating resource"
for i in $(seq 1 30); do
  if kubectl get crd criocredentialproviderconfigs.config.openshift.io &>/dev/null; then
    echo "CRD available, creating CRIOCredentialProviderConfig resource"
    cat <<CRIOPROVIDER | kubectl apply -f - 2>/dev/null || true
apiVersion: config.openshift.io/v1alpha1
kind: CRIOCredentialProviderConfig
metadata:
  name: cluster
spec: {}
CRIOPROVIDER
    break
  fi
  echo "Waiting for CRIOCredentialProviderConfig CRD... (Attempt $i/30)"
  sleep 10
done

echo "## waiting for TechPreview-triggered master MachineConfig rollout"
MAX_RETRIES=80
DELAY_SECONDS=30
retries=0
techpreview_rollout_seen=false
until [ $retries -ge $MAX_RETRIES ]; do
  if kubectl get nodes >/dev/null 2>&1; then
    master_current_config=$(kubectl get node "${master_node_name}" -o jsonpath='{.metadata.annotations.machineconfiguration\.openshift\.io/currentConfig}' 2>/dev/null || true)
    master_desired_config=$(kubectl get node "${master_node_name}" -o jsonpath='{.metadata.annotations.machineconfiguration\.openshift\.io/desiredConfig}' 2>/dev/null || true)
    master_state=$(kubectl get node "${master_node_name}" -o jsonpath='{.metadata.annotations.machineconfiguration\.openshift\.io/state}' 2>/dev/null || true)
    if readiness=$(get_clusteroperator_readiness) && mcp_output=$(kubectl get mcp --no-headers 2>/dev/null); then
      read -r not_available progressing <<< "$readiness"
      updating=$(printf '%s\n' "$mcp_output" | awk '{print $4}' | grep -c True || true)
      if [ -n "$master_desired_config" ] && [ "$master_desired_config" != "$pre_techpreview_master_config" ]; then
        techpreview_rollout_seen=true
      fi
      if [ "$techpreview_rollout_seen" = true ] && [ "$master_current_config" = "$master_desired_config" ] && [ "$master_state" = "Done" ] && [ "$not_available" -eq 0 ] && [ "$progressing" -eq 0 ] && [ "$updating" -eq 0 ]; then
        echo "Cluster is stable after TechPreview enablement and master MachineConfig rollout completed"
        break
      fi
      echo "Cluster not yet stable after TechPreview (rollout_seen=$techpreview_rollout_seen, current=$master_current_config, desired=$master_desired_config, state=$master_state, unavailable=$not_available, progressing=$progressing, mcp_updating=$updating). Retrying... (Attempt $retries/$MAX_RETRIES)"
    else
      echo "Unable to query cluster operators or MachineConfigPools. Retrying... (Attempt $retries/$MAX_RETRIES)"
    fi
  else
    echo "API not reachable. Retrying... (Attempt $retries/$MAX_RETRIES)"
  fi
  retries=$((retries+1))
  sleep $DELAY_SECONDS
done

if [ $retries -eq $MAX_RETRIES ]; then
  echo "Max retries reached waiting for TechPreview MachineConfig rollout. Exiting..."
  # The EXIT trap deletes the cluster. Preserve the reason for a degraded pool
  # before teardown, including failures that happen before conformance starts.
  setup_report_dir="${TEST_REPORT_PATH:-ocp-artifacts}/cluster-setup"
  mkdir -p "$setup_report_dir"
  kubectl --request-timeout=10s get nodes -o yaml > "$setup_report_dir/nodes.yaml" 2>&1 || true
  kubectl --request-timeout=10s get mcp -o yaml > "$setup_report_dir/machineconfigpools.yaml" 2>&1 || true
  kubectl --request-timeout=10s get clusteroperators -o yaml > "$setup_report_dir/clusteroperators.yaml" 2>&1 || true
  timeout 60 kubectl --request-timeout=10s logs -n openshift-machine-config-operator \
    -l k8s-app=machine-config-daemon --all-containers=true --prefix --tail=200 \
    > "$setup_report_dir/machine-config-daemon.log" 2>&1 || true
  exit 1
fi

echo "## wait for MachineConfigPools to finish updating"
retries=0
until [ $retries -ge $MAX_RETRIES ]; do
  updating=$(kubectl get mcp --no-headers 2>/dev/null | awk '{print $4}' | grep -c True || true)
  if [ "$updating" -eq 0 ]; then
    echo "All MachineConfigPools are stable"
    break
  fi
  retries=$((retries+1))
  echo "MachineConfigPools still updating. Retrying... (Attempt $retries/$MAX_RETRIES)"
  sleep $DELAY_SECONDS
done

echo "## wait for registry to be available"
kubectl wait configs.imageregistry.operator.openshift.io/cluster --for=condition=Available --timeout=120s

echo "## build and deploy the software SR-IOV driver on workers"
"$SOFTWARE_SRIOV_DIR/install-ocp.sh" "$SOFTWARE_SRIOV_WORKDIR" "$cluster_name" "$domain_name" "$NUM_OF_WORKERS"

oc create token builder -n "$NAMESPACE" --duration=2h |
  podman login -u serviceaccount --password-stdin "$registry" --tls-verify=false

MAX_RETRIES=20
DELAY_SECONDS=10
retry_push() {
  local retries=0

  until [ $retries -ge $MAX_RETRIES ]; do
    podman push --tls-verify=false "$@" && break
    retries=$((retries+1))
    echo "Command failed. Retrying... (Attempt $retries/$MAX_RETRIES)"
    sleep $DELAY_SECONDS
  done

  if [ $retries -eq $MAX_RETRIES ]; then
    echo "Max retries reached. Exiting..."
    exit 1
  fi
}

retry_push "${SRIOV_NETWORK_OPERATOR_IMAGE}"
podman rmi -fi ${SRIOV_NETWORK_OPERATOR_IMAGE}
retry_push "${SRIOV_NETWORK_CONFIG_DAEMON_IMAGE}"
podman rmi -fi ${SRIOV_NETWORK_CONFIG_DAEMON_IMAGE}
retry_push "${SRIOV_NETWORK_WEBHOOK_IMAGE}"
podman rmi -fi ${SRIOV_NETWORK_WEBHOOK_IMAGE}

echo "## apply CRDs"
# Vendored CRDs (DRA DeviceAttributes/SriovResourcePolicy, Multus NAD) live in the
# Helm chart. The k8s virtual lane installs them via helm; the OCP lane uses
# deploy-setup and must apply them explicitly or the DRA driver crash-loops
# watching missing DeviceAttributes/SriovResourcePolicy APIs.
kubectl apply -f "$root/deployment/sriov-network-operator-chart/crds/"

cat <<EOF | kubectl apply -f -
apiVersion: sriovnetwork.openshift.io/v1
kind: SriovOperatorConfig
metadata:
  name: default
  namespace: ${NAMESPACE}
spec:
  disableDrain: false
  enableInjector: true
  enableOperatorWebhook: true
  logLevel: 2
EOF

export SRIOV_NETWORK_OPERATOR_IMAGE="image-registry.openshift-image-registry.svc:5000/$NAMESPACE/sriov-network-operator:latest"
export SRIOV_NETWORK_CONFIG_DAEMON_IMAGE="image-registry.openshift-image-registry.svc:5000/$NAMESPACE/sriov-network-config-daemon:latest"
export SRIOV_NETWORK_WEBHOOK_IMAGE="image-registry.openshift-image-registry.svc:5000/$NAMESPACE/sriov-network-operator-webhook:latest"

if [[ -v LOCAL_OVS_CNI_IMAGE ]]; then
  podman_tag_and_push "$LOCAL_OVS_CNI_IMAGE" "$registry/$NAMESPACE/ovs-cni:latest"
  export OVS_CNI_IMAGE="image-registry.openshift-image-registry.svc:5000/$NAMESPACE/ovs-cni:latest"
fi

if [[ -v LOCAL_SRIOV_CNI_IMAGE ]]; then
  podman_tag_and_push ${LOCAL_SRIOV_CNI_IMAGE} "$registry/$NAMESPACE/sriov-cni:latest"
  export SRIOV_CNI_IMAGE="image-registry.openshift-image-registry.svc:5000/$NAMESPACE/sriov-cni:latest"
fi

if [[ -v LOCAL_SRIOV_DEVICE_PLUGIN_IMAGE ]]; then
  podman_tag_and_push ${LOCAL_SRIOV_DEVICE_PLUGIN_IMAGE} "$registry/$NAMESPACE/sriov-network-device-plugin:latest"
  export SRIOV_DEVICE_PLUGIN_IMAGE="image-registry.openshift-image-registry.svc:5000/$NAMESPACE/sriov-network-device-plugin:latest"
fi

if [[ -v LOCAL_SRIOV_DRA_DRIVER_IMAGE ]]; then
  podman_tag_and_push "${LOCAL_SRIOV_DRA_DRIVER_IMAGE}" "$registry/$NAMESPACE/dra-driver-sriov:latest"
  export SRIOV_DRA_DRIVER_IMAGE="image-registry.openshift-image-registry.svc:5000/$NAMESPACE/dra-driver-sriov:latest"
fi

if [[ -v LOCAL_NETWORK_RESOURCES_INJECTOR_IMAGE ]]; then
  podman_tag_and_push ${LOCAL_NETWORK_RESOURCES_INJECTOR_IMAGE} "$registry/$NAMESPACE/network-resources-injector:latest"
  export NETWORK_RESOURCES_INJECTOR_IMAGE="image-registry.openshift-image-registry.svc:5000/$NAMESPACE/network-resources-injector:latest"
fi

if [[ -v LOCAL_SRIOV_NETWORK_METRICS_EXPORTER_IMAGE ]]; then
  podman_tag_and_push ${LOCAL_SRIOV_NETWORK_METRICS_EXPORTER_IMAGE} "$registry/$NAMESPACE/sriov-network-metrics-exporter:latest"
  export METRICS_EXPORTER_IMAGE="image-registry.openshift-image-registry.svc:5000/$NAMESPACE/sriov-network-metrics-exporter:latest"
fi

podman logout "$registry"

echo "## deploying SRIOV Network Operator"
hack/deploy-setup.sh $NAMESPACE
kubectl -n "$NAMESPACE" patch configmap supported-nic-ids --type=merge \
  -p '{"data":{"KubeVirtCI_software_e1000":"e1a5 1000 100e"}}'

function cluster_info {
  if [[ -v TEST_REPORT_PATH ]]; then
    kubectl cluster-info dump --namespaces ${NAMESPACE},${MULTUS_NAMESPACE} --output-directory "${root}/${TEST_REPORT_PATH}/cluster-info"
  fi
}
trap cluster_info ERR

echo "## wait for sriov operator to be ready"
hack/deploy-wait.sh

# Refresh the supported IDs cached by the daemon and admission webhook.
kubectl -n "$NAMESPACE" rollout restart daemonset/sriov-network-config-daemon daemonset/operator-webhook
kubectl -n "$NAMESPACE" rollout status daemonset/sriov-network-config-daemon --timeout=400s
kubectl -n "$NAMESPACE" rollout status daemonset/operator-webhook --timeout=400s

if [ -z $SKIP_TEST ]; then
  echo "## run sriov e2e conformance tests"

  if [[ -v TEST_REPORT_PATH ]]; then
    export JUNIT_OUTPUT="${root}/${TEST_REPORT_PATH}/conformance-test-report"
  fi

  SUITE=./test/conformance hack/run-e2e-conformance.sh
fi
