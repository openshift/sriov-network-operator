package cluster

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"regexp"
	"strings"
	"time"

	corev1 "k8s.io/api/core/v1"
	k8serrors "k8s.io/apimachinery/pkg/api/errors"
	"k8s.io/apimachinery/pkg/api/meta"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/util/wait"
	"k8s.io/client-go/kubernetes"
	"k8s.io/utils/ptr"
	runtimeclient "sigs.k8s.io/controller-runtime/pkg/client"

	sriovv1 "github.com/k8snetworkplumbingwg/sriov-network-operator/api/v1"
	"github.com/k8snetworkplumbingwg/sriov-network-operator/pkg/consts"
	"github.com/k8snetworkplumbingwg/sriov-network-operator/pkg/vars"
	testclient "github.com/k8snetworkplumbingwg/sriov-network-operator/test/util/client"
	"github.com/k8snetworkplumbingwg/sriov-network-operator/test/util/nodes"
	"github.com/k8snetworkplumbingwg/sriov-network-operator/test/util/pod"
)

// EnabledNodes provides info on sriov enabled nodes of the cluster.
type EnabledNodes struct {
	Nodes               []string
	States              map[string]sriovv1.SriovNetworkNodeState
	IsSecureBootEnabled map[string]bool
}

var (
	supportedPFDrivers        = []string{"mlx5_core", "i40e", "ixgbe", "ice", "igb", "ena"}
	supportedSwitchdevDrivers = []string{"mlx5_core", "ice"}
	supportedVFDrivers        = []string{"iavf", "vfio-pci", "mlx5_core", "igbvf", "ena"}
	mlxVendorID               = "15b3"
	intelVendorID             = "8086"
)

func init() {
	if VirtualCluster() {
		supportedPFDrivers = append(supportedPFDrivers, "mock_smartnic_pf")
		supportedSwitchdevDrivers = append(supportedSwitchdevDrivers, "mock_smartnic_pf")
		supportedVFDrivers = append(supportedVFDrivers, "mock_smartnic_vf")
	}
}

// Name of environment variable to filter which decives can be discovered by FindSriovDevices and FindOneSriovDevice.
// The filter is a regexp matched against node names and device name in the form <node_name>:<device_name>
//
// For example, given the following devices in the cluster:
//
// worker-0:eno1
// worker-0:eno2
// worker-1:eno1
// worker-1:eno2
// worker-1:ens1f0
// worker-1:ens1f1
//
// Values:
// - `.*:eno1` matches `worker-0:eno1,worker-1:eno1`
// - `worker-0:eno.*` matches `worker-0:eno1,worker-0:eno2`
// - `worker-0:eno1|worker-1:eno2` matches `worker-0:eno1,worker-1:eno2`
const NodeAndDeviceNameFilterEnvVar string = "SRIOV_NODE_AND_DEVICE_NAME_FILTER"

// DiscoverSriov retrieves Sriov related information of a given cluster.
func DiscoverSriov(clients *testclient.ClientSet, operatorNamespace string) (*EnabledNodes, error) {
	nodeStates := &sriovv1.SriovNetworkNodeStateList{}
	err := clients.List(context.Background(), nodeStates, &runtimeclient.ListOptions{Namespace: operatorNamespace})
	if err != nil {
		return nil, fmt.Errorf("failed to retrieve note states %v", err)
	}
	fmt.Printf("nodeStates: %+v\n", nodeStates)

	res := &EnabledNodes{}
	res.States = make(map[string]sriovv1.SriovNetworkNodeState)
	res.Nodes = make([]string, 0)
	res.IsSecureBootEnabled = make(map[string]bool)

	ss, err := nodes.MatchingOptionalSelectorState(clients, nodeStates.Items)
	if err != nil {
		return nil, fmt.Errorf("failed to find matching node states %v", err)
	}

	err = sriovv1.InitNicIDMapFromConfigMap(kubernetes.NewForConfigOrDie(clients.Config), operatorNamespace)
	if err != nil {
		return nil, fmt.Errorf("failed to InitNicIdMap %v", err)
	}

	for _, state := range ss {
		isStable, err := stateStable(state)
		if err != nil {
			return nil, err
		}
		if !isStable {
			return nil, fmt.Errorf("node %s conditions not stable (Ready/Progressing/Drain)", state.Name)
		}

		node := state.Name
		for _, itf := range state.Status.Interfaces {
			if IsPFDriverSupported(itf.Driver) && sriovv1.IsSupportedDevice(itf.DeviceID) {
				res.Nodes = append(res.Nodes, node)
				res.States[node] = state
				break
			}
		}
	}

	for _, node := range res.Nodes {
		isSecureBootEnabled, err := GetNodeSecureBootState(clients, node, operatorNamespace)
		if err != nil {
			return nil, err
		}

		res.IsSecureBootEnabled[node] = isSecureBootEnabled
	}

	if len(res.Nodes) == 0 {
		return nil, fmt.Errorf("no sriov enabled node found")
	}
	return res, nil
}

// FindOneSriovDevice retrieves a valid sriov device for the given node, filtered by `SRIOV_NODE_AND_DEVICE_NAME_FILTER` environment variable.
func (n *EnabledNodes) FindOneSriovDevice(node string) (*sriovv1.InterfaceExt, error) {
	ret, err := n.FindSriovDevices(node)
	if err != nil {
		return nil, err
	}

	if len(ret) == 0 {
		return nil, fmt.Errorf("unable to find sriov devices in node %s", node)
	}

	return ret[0], nil
}

// FindSriovDevices retrieves all valid sriov devices for the given node, filtered by `SRIOV_NODE_AND_DEVICE_NAME_FILTER` environment variable.
func (n *EnabledNodes) FindSriovDevices(node string) ([]*sriovv1.InterfaceExt, error) {
	devices, err := n.FindSriovDevicesIgnoreFilters(node)
	if err != nil {
		return nil, err
	}

	sriovDeviceNameFilter, ok := os.LookupEnv(NodeAndDeviceNameFilterEnvVar)
	if !ok {
		return devices, nil
	}

	filteredDevices := []*sriovv1.InterfaceExt{}
	for _, device := range devices {
		match, err := regexp.MatchString(sriovDeviceNameFilter, node+":"+device.Name)
		if err != nil {
			return nil, err
		}

		if match {
			filteredDevices = append(filteredDevices, device)
		}
	}

	return filteredDevices, nil
}

// FindSriovDevicesAndNode retrieves the node with the most number of SRIOV devices after filtering by `SRIOV_NODE_AND_DEVICE_NAME_FILTER` environment variable.
func (n *EnabledNodes) FindSriovDevicesAndNode() (string, []*sriovv1.InterfaceExt, error) {
	errs := []error{}

	retNode := ""
	retDevices := []*sriovv1.InterfaceExt{}

	for _, node := range n.Nodes {
		devices, err := n.FindSriovDevices(node)
		if err != nil {
			errs = append(errs, err)
			continue
		}

		if len(devices) > len(retDevices) {
			retNode = node
			retDevices = devices
		}
	}

	if len(retDevices) == 0 {
		return "", nil, fmt.Errorf("can't find any SR-IOV devices in cluster's nodes: %w", errors.Join(errs...))
	}

	return retNode, retDevices, nil
}

// FindSwitchdevDevicesAndNode selects unused switchdev devices independently of
// the device-name filter used by regular conformance tests. Nodes remain scoped
// by NODES_SELECTOR during discovery.
func (n *EnabledNodes) FindSwitchdevDevicesAndNode(clients *testclient.ClientSet, namespace string) (string, []*sriovv1.InterfaceExt, error) {
	retNode := ""
	retDevices := []*sriovv1.InterfaceExt{}
	for _, node := range n.Nodes {
		devices, err := n.FindSriovDevicesIgnoreFilters(node)
		if err != nil {
			return "", nil, err
		}
		devices, err = FindUnusedSriovDevices(clients, node, namespace, devices, true)
		if err != nil {
			return "", nil, err
		}
		switchdev := []*sriovv1.InterfaceExt{}
		for _, device := range devices {
			if sriovv1.StringInArray(device.Driver, supportedSwitchdevDrivers) {
				switchdev = append(switchdev, device)
			}
		}
		if len(switchdev) > len(retDevices) {
			retNode, retDevices = node, switchdev
		}
	}
	return retNode, retDevices, nil
}

// FindUnusedSriovDevices excludes default-route interfaces and OVS ports,
// optionally requiring carrier for traffic tests.
func FindUnusedSriovDevices(clients *testclient.ClientSet, node, namespace string, devices []*sriovv1.InterfaceExt, requireLinkUp bool) (unused []*sriovv1.InterfaceExt, err error) {
	if len(devices) == 0 {
		return nil, nil
	}
	executor, err := createPodOnNode(clients, node, namespace)
	if err != nil {
		return nil, err
	}
	defer func() {
		err = errors.Join(err, clients.Pods(namespace).Delete(context.Background(), executor.Name, metav1.DeleteOptions{GracePeriodSeconds: ptr.To(int64(0))}))
	}()
	var routes []string
	for _, family := range []string{"-4", "-6"} {
		stdout, stderr, err := pod.ExecCommand(clients, executor, "ip", family, "route", "show", "table", "all")
		if err != nil {
			return nil, fmt.Errorf("query routes on %s: %s: %w", node, stderr, err)
		}
		routes = append(routes, strings.Split(stdout, "\n")...)
	}
	for _, device := range devices {
		if IsDefaultRouteInterface(device.Name, routes) {
			continue
		}
		stdout, stderr, err := pod.ExecCommand(clients, executor, "ip", "link", "show", "dev", device.Name)
		if err != nil || stdout == "" {
			fmt.Printf("Can't query link state for device [%s]: stderr:[%s] error:[%v]\n", device.Name, stderr, err)
			continue
		}
		if isUnusedSriovLink(stdout, requireLinkUp) {
			unused = append(unused, device)
		}
	}
	return unused, nil
}

func isUnusedSriovLink(link string, requireLinkUp bool) bool {
	return !strings.Contains(link, "master ovs-system") && (!requireLinkUp || strings.Contains(link, "LOWER_UP"))
}

func IsDefaultRouteInterface(name string, routes []string) bool {
	for _, route := range routes {
		fields := strings.Fields(route)
		if len(fields) == 0 || fields[0] != "default" {
			continue
		}
		for i := 1; i+1 < len(fields); i++ {
			if fields[i] == "dev" && fields[i+1] == name {
				return true
			}
		}
	}
	return false
}

// FindSriovDevicesIgnoreFilters retrieves all valid sriov devices for the given node.
func (n *EnabledNodes) FindSriovDevicesIgnoreFilters(node string) ([]*sriovv1.InterfaceExt, error) {
	devices := []*sriovv1.InterfaceExt{}
	s, ok := n.States[node]
	if !ok {
		return nil, fmt.Errorf("node %s not found", node)
	}

	for i, itf := range s.Status.Interfaces {
		if IsPFDriverSupported(itf.Driver) && sriovv1.IsSupportedDevice(itf.DeviceID) {
			// Skip mlx interfaces if secure boot is enabled
			// TODO: remove this when mlx support secure boot/lockdown mode
			if itf.Vendor == mlxVendorID && n.IsSecureBootEnabled[node] {
				continue
			}

			// if the sriov is not enable in the kernel for intel nic the totalVF will be 0 so we skip the device
			// That is not the case for Mellanox devices that will report 0 until we configure the sriov interfaces
			// with the mstconfig package
			if itf.Vendor == intelVendorID && itf.TotalVfs == 0 {
				continue
			}

			devices = append(devices, &s.Status.Interfaces[i])
		}
	}
	return devices, nil
}

// FindOneSriovNodeAndDevice finds a cluster node with one SR-IOV devices respecting the `SRIOV_NODE_AND_DEVICE_NAME_FILTER` filter.
func (n *EnabledNodes) FindOneSriovNodeAndDevice() (string, *sriovv1.InterfaceExt, error) {
	errs := []error{}
	for _, node := range n.Nodes {
		devices, err := n.FindSriovDevices(node)
		if err != nil {
			errs = append(errs, err)
			continue
		}

		if len(devices) > 0 {
			return node, devices[0], nil
		}
	}

	return "", nil, fmt.Errorf("can't find any SR-IOV devices in cluster's nodes: %w", errors.Join(errs...))
}

// FindOneSoftwareVfioSriovDevice selects the VFIO-only software PF independently
// of the netdevice filter. Mixed netdevice/VFIO tests must use a native PF.
func (n *EnabledNodes) FindOneSoftwareVfioSriovDevice() (string, sriovv1.InterfaceExt) {
	for _, node := range n.Nodes {
		for _, nic := range n.States[node].Status.Interfaces {
			if nic.Driver == "kubevirtci-e1000-pf" && nic.Vendor == "e1a5" && nic.DeviceID == "1000" && nic.TotalVfs > 0 {
				return node, nic
			}
		}
	}
	return "", sriovv1.InterfaceExt{}
}

// FindOneVfioSriovDevice retrieves a node with a valid sriov device for vfio
func (n *EnabledNodes) FindOneVfioSriovDevice() (string, sriovv1.InterfaceExt) {
	for _, node := range n.Nodes {
		devices, err := n.FindSriovDevices(node)
		if err != nil {
			return "", sriovv1.InterfaceExt{}
		}

		for _, nic := range devices {
			if nic.Vendor == intelVendorID && sriovv1.IsSupportedModel(nic.Vendor, nic.DeviceID) && nic.TotalVfs != 0 {
				return node, *nic
			}
		}
	}
	return "", sriovv1.InterfaceExt{}
}

// FindOneMellanoxSriovDevice retrieves a valid sriov device for the given node.
func (n *EnabledNodes) FindOneMellanoxSriovDevice(node string) (*sriovv1.InterfaceExt, error) {
	// return error here as mlx interfaces are not supported when secure boot is enabled
	// TODO: remove this when mlx support secure boot/lockdown mode
	if n.IsSecureBootEnabled[node] {
		return nil, fmt.Errorf("secure boot is enabled on the node mellanox cards are not supported")
	}

	devices, err := n.FindSriovDevices(node)
	if err != nil {
		return nil, fmt.Errorf("unable to find a mellanox sriov devices in node %s: %w", node, err)
	}

	for _, nic := range devices {
		if nic.Vendor == mlxVendorID && sriovv1.IsSupportedModel(nic.Vendor, nic.DeviceID) {
			return nic, nil
		}
	}

	return nil, fmt.Errorf("no Mellanox devices found in node %s. Available devices [%+v]", node, devices)
}

// SriovStable checks current-generation config and policy
// readiness, node configuration, and daemon readiness.
func SriovStable(operatorNamespace string, clients *testclient.ClientSet) (bool, error) {
	policies := &sriovv1.SriovNetworkNodePolicyList{}
	if err := clients.List(context.Background(), policies, runtimeclient.InNamespace(operatorNamespace)); err != nil {
		return false, fmt.Errorf("failed to fetch node policies: %w", err)
	}
	for _, policy := range policies.Items {
		if policy.Name == consts.DefaultPolicyName {
			continue
		}
		ready := meta.FindStatusCondition(policy.Status.Conditions, sriovv1.ConditionReady)
		if ready == nil || ready.Status != metav1.ConditionTrue || ready.ObservedGeneration != policy.Generation {
			return false, nil
		}
	}

	nodeStates := &sriovv1.SriovNetworkNodeStateList{}
	err := clients.List(context.Background(), nodeStates, &runtimeclient.ListOptions{Namespace: operatorNamespace})
	switch err {
	case io.ErrUnexpectedEOF:
		return false, err
	case nil:
		break
	default:
		return false, fmt.Errorf("failed to fetch nodes state %v", err)
	}

	if len(nodeStates.Items) == 0 {
		return false, nil
	}
	configuredNodes := 0
	for _, state := range nodeStates.Items {
		nodeReady, err := stateStable(state)
		if err != nil {
			return false, err
		}
		if !nodeReady {
			return false, nil
		}
		if len(state.Spec.Interfaces) > 0 {
			configuredNodes++
		}
	}
	config := &sriovv1.SriovOperatorConfig{}
	if err := clients.Get(context.Background(), runtimeclient.ObjectKey{
		Namespace: operatorNamespace, Name: consts.DefaultConfigName,
	}, config); err != nil {
		return false, fmt.Errorf("failed to fetch operator config: %w", err)
	}
	ready := meta.FindStatusCondition(config.Status.Conditions, sriovv1.ConditionReady)
	if ready == nil || ready.Status != metav1.ConditionTrue || ready.ObservedGeneration != config.Generation {
		return false, nil
	}
	providerName, providerNodes := "sriov-device-plugin", configuredNodes
	if config.Spec.FeatureGates[consts.DynamicResourceAllocationFeatureGate] {
		// DRA runs on all managed nodes, including nodes with no configured VFs.
		providerName, providerNodes = consts.DRADriverDaemonSetName, len(nodeStates.Items)
	}
	for name, expected := range map[string]int{
		"sriov-network-config-daemon": len(nodeStates.Items),
		providerName:                  providerNodes,
	} {
		if expected == 0 {
			continue
		}
		plugin, err := clients.DaemonSets(operatorNamespace).Get(context.Background(), name, metav1.GetOptions{})
		if k8serrors.IsNotFound(err) {
			return false, nil
		}
		if err != nil {
			return false, err
		}
		if plugin.Status.ObservedGeneration != plugin.Generation ||
			int(plugin.Status.DesiredNumberScheduled) < expected ||
			plugin.Status.NumberReady != plugin.Status.DesiredNumberScheduled ||
			plugin.Status.UpdatedNumberScheduled != plugin.Status.DesiredNumberScheduled {
			return false, nil
		}
	}
	return true, nil
}

func stateStable(state sriovv1.SriovNetworkNodeState) (bool, error) {
	readyCond := meta.FindStatusCondition(state.Status.Conditions, sriovv1.ConditionReady)
	if readyCond == nil || readyCond.Status != metav1.ConditionTrue || readyCond.ObservedGeneration != state.Generation {
		return false, nil
	}

	progressingCond := meta.FindStatusCondition(state.Status.Conditions, sriovv1.ConditionProgressing)
	if progressingCond != nil && progressingCond.Status == metav1.ConditionTrue {
		return false, nil
	}

	drainCond := meta.FindStatusCondition(state.Status.Conditions, sriovv1.ConditionDraining)
	if drainCond != nil && drainCond.Status == metav1.ConditionTrue {
		return false, nil
	}

	return true, nil
}

func IsPFDriverSupported(driver string) bool {
	for _, supportedDriver := range supportedPFDrivers {
		if strings.Contains(driver, supportedDriver) {
			return true
		}
	}
	return false
}

func IsVFDriverSupported(driver string) bool {
	for _, supportedDriver := range supportedVFDrivers {
		if strings.Contains(driver, supportedDriver) {
			return true
		}
	}
	return false
}

func IsClusterStable(clients *testclient.ClientSet) (bool, error) {
	nodes, err := clients.CoreV1Interface.Nodes().List(context.Background(), metav1.ListOptions{})
	if err != nil {
		return false, err
	}

	for _, node := range nodes.Items {
		if node.Spec.Unschedulable {
			return false, nil
		}
		ready := false
		for _, condition := range node.Status.Conditions {
			if condition.Type == corev1.NodeReady {
				ready = condition.Status == corev1.ConditionTrue
				break
			}
		}
		if !ready {
			return false, nil
		}

		// A node can still be schedulable and report Ready while an OpenShift
		// MachineConfig update is about to reboot it. Wait for that update too.
		// These annotations are absent on Kubernetes nodes.
		if node.Annotations["machineconfiguration.openshift.io/currentConfig"] != node.Annotations[consts.DesiredMachineConfigAnnotation] {
			return false, nil
		}
		if state := node.Annotations["machineconfiguration.openshift.io/state"]; state != "" && state != "Done" {
			return false, nil
		}
	}

	return true, nil
}

// IsSingleNode validates if the environment is single node cluster
// This is done by checking numer of nodes, it can later be substituted by an env variable if needed
func IsSingleNode(clients *testclient.ClientSet) (bool, error) {
	nodes, err := clients.CoreV1Interface.Nodes().List(context.Background(), metav1.ListOptions{})
	if err != nil {
		return false, err
	}
	return len(nodes.Items) == 1, nil
}

func GetNodeDrainState(clients *testclient.ClientSet, operatorNamespace string) (bool, error) {
	sriovOperatorConfg := &sriovv1.SriovOperatorConfig{}
	err := clients.Get(context.TODO(), runtimeclient.ObjectKey{Name: "default", Namespace: operatorNamespace}, sriovOperatorConfg)
	return sriovOperatorConfg.Spec.DisableDrain, err
}

func SetDisableNodeDrainState(clients *testclient.ClientSet, operatorNamespace string, state bool) error {
	sriovOperatorConfg := &sriovv1.SriovOperatorConfig{}
	err := clients.Get(context.TODO(), runtimeclient.ObjectKey{Name: "default", Namespace: operatorNamespace}, sriovOperatorConfg)
	if err != nil {
		return err
	}
	sriovOperatorConfg.Spec.DisableDrain = state
	err = clients.Update(context.TODO(), sriovOperatorConfg)
	if err != nil {
		return err
	}
	return nil
}

func GetNodeSecureBootState(clients *testclient.ClientSet, nodeName, namespace string) (bool, error) {
	runningPod, err := createPodOnNode(clients, nodeName, namespace)
	if err != nil {
		return false, fmt.Errorf("failed to create pod on node %s: %w", nodeName, err)
	}
	defer func() {
		err = clients.Pods(namespace).Delete(context.Background(), runningPod.Name, metav1.DeleteOptions{GracePeriodSeconds: ptr.To(int64(0))})
		if err != nil {
			err = fmt.Errorf("failed to remove the check secure boot status pod for node %s: %w", nodeName, err)
		}
	}()

	stdout, stderr, err := pod.ExecCommand(clients, runningPod, "cat", "/host/sys/kernel/security/lockdown")

	if strings.Contains(stderr, "No such file or directory") {
		return false, nil
	}
	if err != nil {
		return false, fmt.Errorf("secureboot check error stdout:[%s] stderr:[%s]: %w", stdout, stderr, err)
	}

	return strings.Contains(stdout, "[integrity]") || strings.Contains(stdout, "[confidentiality]"), nil
}

// createPodOnNode creates a pod on the given node with privileged capabilities host network and host path mounted
func createPodOnNode(clients *testclient.ClientSet, nodeName, namespace string) (*corev1.Pod, error) {
	podDefinition := pod.GetDefinition()
	podDefinition = pod.RedefineWithNodeSelector(podDefinition, nodeName)
	podDefinition = pod.RedefineAsPrivileged(podDefinition)
	podDefinition.Namespace = namespace

	volume := corev1.Volume{Name: "host", VolumeSource: corev1.VolumeSource{HostPath: &corev1.HostPathVolumeSource{Path: "/"}}}
	mount := corev1.VolumeMount{Name: "host", MountPath: consts.Host}
	podDefinition = pod.RedefineWithHostNetwork(pod.RedefineWithMount(podDefinition, volume, mount))
	created, err := clients.Pods(namespace).Create(context.Background(), podDefinition, metav1.CreateOptions{})
	if err != nil {
		return nil, fmt.Errorf("failed to create pod on node %s: %w", nodeName, err)
	}

	var runningPod *corev1.Pod
	err = wait.PollUntilContextTimeout(context.Background(), time.Second, 3*time.Minute, true, func(ctx context.Context) (bool, error) {
		runningPod, err = clients.Pods(namespace).Get(ctx, created.Name, metav1.GetOptions{})
		if err != nil {
			return false, err
		}

		if runningPod.Status.Phase != corev1.PodRunning {
			return false, nil
		}

		return true, nil
	})
	if err != nil {
		return nil, fmt.Errorf("failed pod is not running on node %s: %w", nodeName, err)
	}
	return runningPod, nil
}

func VirtualCluster() bool {
	if v, exist := os.LookupEnv("CLUSTER_HAS_EMULATED_PF"); exist && v != "" {
		return true
	}
	return false
}

// DiscoverSriovForAws discovers sriov nodes for AWS platform
// In this case we must filter out the nics that are connected to the ovs bridge
// so we don't use move them into the container and lose connectivity to the host
func DiscoverSriovForAws(clients *testclient.ClientSet, operatorNamespace string) (*EnabledNodes, error) {
	// Discover sriov nodes
	tmpEnabledNodes, err := DiscoverSriov(clients, operatorNamespace)
	if err != nil {
		return nil, fmt.Errorf("failed to discover sriov nodes: %w", err)
	}
	fmt.Printf("tmpEnabledNodes: %+v\n", tmpEnabledNodes)

	res := &EnabledNodes{}
	res.States = make(map[string]sriovv1.SriovNetworkNodeState)
	res.Nodes = make([]string, 0)
	res.IsSecureBootEnabled = make(map[string]bool)

	for _, node := range tmpEnabledNodes.Nodes {
		// Get the ovs bridge connected nics so we can filter out the nics that are connected to the ovs bridge
		ovsBridgeConnectedNicsMap, err := getOvsBridgeConnectedNics(clients, node, operatorNamespace)
		if err != nil {
			return nil, fmt.Errorf("failed to get ovs bridge connected nics on node %s: %w", node, err)
		}

		fmt.Printf("ovsBridgeConnectedNicsMap: %+v\n", ovsBridgeConnectedNicsMap)

		ifaceList := sriovv1.InterfaceExts{}
		for _, nic := range tmpEnabledNodes.States[node].Status.Interfaces {
			// If the nic is not connected to the ovs bridge, add it to the list
			if !ovsBridgeConnectedNicsMap[nic.Name] {
				fmt.Printf("adding nic %s to the list for node %s\n", nic.Name, node)
				ifaceList = append(ifaceList, nic)
			}
		}
		// If there are any nics that are not connected to the ovs bridge, add the node to the result
		if len(ifaceList) > 0 {
			res.Nodes = append(res.Nodes, node)
			nodeState := tmpEnabledNodes.States[node]
			nodeState.Status.Interfaces = ifaceList
			res.States[node] = nodeState
			res.IsSecureBootEnabled[node] = tmpEnabledNodes.IsSecureBootEnabled[node]
		}
	}
	return res, nil
}

func getOvsBridgeConnectedNics(clients *testclient.ClientSet, nodeName, operatorNamespace string) (map[string]bool, error) {
	runningPod, err := createPodOnNode(clients, nodeName, operatorNamespace)
	if err != nil {
		return nil, fmt.Errorf("failed to create pod on node %s: %w", nodeName, err)
	}
	defer func() {
		err = clients.Pods(operatorNamespace).Delete(context.Background(), runningPod.Name, metav1.DeleteOptions{GracePeriodSeconds: ptr.To(int64(0))})
		if err != nil {
			err = fmt.Errorf("failed to remove the check ovs bridge connected nics pod for node %s: %w", nodeName, err)
		}
	}()

	stdout, stderr, err := pod.ExecCommand(clients, runningPod, "sh", "-c", "ip l | grep \"master ovs-system\" | grep -v \"@\" | awk '{print $2}' | tr -d ':'")
	if err != nil {
		return nil, fmt.Errorf("failed to get ovs bridge connected nics on node %s: stdout:[%s] stderr:[%s]: %w", nodeName, stdout, stderr, err)
	}
	ifaceMap := make(map[string]bool)
	ifaceList := strings.Split(stdout, "\n")
	for _, iface := range ifaceList {
		if iface != "" {
			ifaceMap[iface] = true
		}
	}
	return ifaceMap, nil
}

// GetPlatformType retrieves the platform type of the cluster
// all the nodes in the selector must have the same platform type we only return the first one found
func GetPlatformType(clients *testclient.ClientSet, operatorNamespace string) (consts.PlatformTypes, error) {
	nodeStates := &sriovv1.SriovNetworkNodeStateList{}
	err := clients.List(context.Background(), nodeStates, &runtimeclient.ListOptions{Namespace: operatorNamespace})
	if err != nil {
		return consts.Baremetal, fmt.Errorf("failed to retrieve note states %v", err)
	}

	ss, err := nodes.MatchingOptionalSelectorState(clients, nodeStates.Items)
	if err != nil {
		return consts.Baremetal, fmt.Errorf("failed to find matching node states %v", err)
	}
	if len(ss) == 0 {
		return consts.Baremetal, fmt.Errorf("no nodes found in the selector")
	}

	nodeObj := &corev1.Node{}
	err = clients.Get(context.Background(), runtimeclient.ObjectKey{Name: ss[0].Name}, nodeObj)
	if err != nil {
		return consts.Baremetal, fmt.Errorf("failed to get node %s %v", ss[0].Name, err)
	}

	return vars.GetPlatformType(nodeObj.Spec.ProviderID), nil
}
