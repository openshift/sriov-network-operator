package cluster

import (
	"context"
	"os"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	appsv1 "k8s.io/api/apps/v1"
	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime"
	k8sfake "k8s.io/client-go/kubernetes/fake"
	"sigs.k8s.io/controller-runtime/pkg/client/fake"

	sriovv1 "github.com/k8snetworkplumbingwg/sriov-network-operator/api/v1"
	"github.com/k8snetworkplumbingwg/sriov-network-operator/pkg/consts"
	testclient "github.com/k8snetworkplumbingwg/sriov-network-operator/test/util/client"
)

func TestIsClusterStableWaitsForNodeRecovery(t *testing.T) {
	for _, tc := range []struct {
		name        string
		ready       corev1.ConditionStatus
		cordoned    bool
		annotations map[string]string
		stable      bool
	}{
		{name: "ready Kubernetes node", ready: corev1.ConditionTrue, stable: true},
		{name: "cordoned node", ready: corev1.ConditionTrue, cordoned: true},
		{name: "missing readiness"},
		{name: "not ready", ready: corev1.ConditionFalse},
		{name: "kubelet stopped reporting", ready: corev1.ConditionUnknown},
		{name: "MachineConfig update pending before reboot", ready: corev1.ConditionTrue, annotations: map[string]string{
			"machineconfiguration.openshift.io/currentConfig": "rendered-worker-old",
			"machineconfiguration.openshift.io/desiredConfig": "rendered-worker-new",
			"machineconfiguration.openshift.io/state":         "Done",
		}},
		{name: "MachineConfig reboot in progress", ready: corev1.ConditionUnknown, annotations: map[string]string{
			"machineconfiguration.openshift.io/currentConfig": "rendered-worker-old",
			"machineconfiguration.openshift.io/desiredConfig": "rendered-worker-new",
			"machineconfiguration.openshift.io/state":         "Working",
		}},
		{name: "MachineConfig update still working", ready: corev1.ConditionTrue, annotations: map[string]string{
			"machineconfiguration.openshift.io/currentConfig": "rendered-worker-new",
			"machineconfiguration.openshift.io/desiredConfig": "rendered-worker-new",
			"machineconfiguration.openshift.io/state":         "Working",
		}},
		{name: "MachineConfig degraded", ready: corev1.ConditionTrue, annotations: map[string]string{
			"machineconfiguration.openshift.io/currentConfig": "rendered-worker-new",
			"machineconfiguration.openshift.io/desiredConfig": "rendered-worker-new",
			"machineconfiguration.openshift.io/state":         "Degraded",
		}},
		{name: "MachineConfig rollout complete", ready: corev1.ConditionTrue, stable: true, annotations: map[string]string{
			"machineconfiguration.openshift.io/currentConfig": "rendered-worker-new",
			"machineconfiguration.openshift.io/desiredConfig": "rendered-worker-new",
			"machineconfiguration.openshift.io/state":         "Done",
		}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			node := &corev1.Node{
				ObjectMeta: metav1.ObjectMeta{Name: "worker", Annotations: tc.annotations},
				Spec:       corev1.NodeSpec{Unschedulable: tc.cordoned},
			}
			if tc.ready != "" {
				node.Status.Conditions = []corev1.NodeCondition{{Type: corev1.NodeReady, Status: tc.ready}}
			}
			kube := k8sfake.NewSimpleClientset(node)
			clients := &testclient.ClientSet{CoreV1Interface: kube.CoreV1()}
			stable, err := IsClusterStable(clients)
			require.NoError(t, err)
			assert.Equal(t, tc.stable, stable)
		})
	}
}

// TestSriovStableWaitsForPoliciesAndDaemons rejects stale policy status even when nodes and daemons are ready.
func TestSriovStableWaitsForPoliciesAndDaemons(t *testing.T) {
	scheme := runtime.NewScheme()
	assert.NoError(t, sriovv1.AddToScheme(scheme))
	state := &sriovv1.SriovNetworkNodeState{
		ObjectMeta: metav1.ObjectMeta{Name: "worker", Namespace: "operator"},
		Spec:       sriovv1.SriovNetworkNodeStateSpec{Interfaces: sriovv1.Interfaces{{Name: "msnicp0"}}},
		Status: sriovv1.SriovNetworkNodeStateStatus{Conditions: []metav1.Condition{
			{Type: sriovv1.ConditionReady, Status: metav1.ConditionTrue},
		}},
	}
	plugin := &appsv1.DaemonSet{
		ObjectMeta: metav1.ObjectMeta{Name: "sriov-device-plugin", Namespace: "operator", Generation: 1},
		Status:     appsv1.DaemonSetStatus{ObservedGeneration: 1, DesiredNumberScheduled: 1, UpdatedNumberScheduled: 1},
	}
	configDaemon := plugin.DeepCopy()
	configDaemon.Name = "sriov-network-config-daemon"
	configDaemon.Status.NumberReady = 1
	kube := k8sfake.NewSimpleClientset(plugin, configDaemon)
	config := &sriovv1.SriovOperatorConfig{
		ObjectMeta: metav1.ObjectMeta{Name: consts.DefaultConfigName, Namespace: "operator"},
		Status: sriovv1.SriovOperatorConfigStatus{
			ConditionStatus: sriovv1.ConditionStatus{Conditions: []metav1.Condition{
				{Type: sriovv1.ConditionReady, Status: metav1.ConditionTrue},
			}},
		},
	}
	clients := &testclient.ClientSet{
		Client:          fake.NewClientBuilder().WithScheme(scheme).WithObjects(state, config).Build(),
		AppsV1Interface: kube.AppsV1(),
	}
	stable, err := SriovStable("operator", clients)
	assert.NoError(t, err)
	assert.False(t, stable)
	plugin.Status.NumberReady = 1
	_, err = kube.AppsV1().DaemonSets("operator").UpdateStatus(context.Background(), plugin, metav1.UpdateOptions{})
	assert.NoError(t, err)
	stable, err = SriovStable("operator", clients)
	assert.NoError(t, err)
	assert.True(t, stable)
	for _, tc := range []struct {
		name       string
		policyName string
		namespace  string
		conditions []metav1.Condition
		stable     bool
	}{
		{name: "missing condition"},
		{name: "not ready", conditions: []metav1.Condition{{Type: sriovv1.ConditionReady, Status: metav1.ConditionFalse, ObservedGeneration: 2}}},
		{name: "unknown", conditions: []metav1.Condition{{Type: sriovv1.ConditionReady, Status: metav1.ConditionUnknown, ObservedGeneration: 2}}},
		{name: "stale ready", conditions: []metav1.Condition{{Type: sriovv1.ConditionReady, Status: metav1.ConditionTrue, ObservedGeneration: 1}}},
		{name: "current ready", conditions: []metav1.Condition{{Type: sriovv1.ConditionReady, Status: metav1.ConditionTrue, ObservedGeneration: 2}}, stable: true},
		{name: "ignored default policy", policyName: consts.DefaultPolicyName, stable: true},
		{name: "another namespace", namespace: "other-operator", stable: true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			policy := &sriovv1.SriovNetworkNodePolicy{
				ObjectMeta: metav1.ObjectMeta{Name: "policy", Namespace: "operator", Generation: 2},
				Status:     sriovv1.SriovNetworkNodePolicyStatus{ConditionStatus: sriovv1.ConditionStatus{Conditions: tc.conditions}},
			}
			if tc.policyName != "" {
				policy.Name = tc.policyName
			}
			if tc.namespace != "" {
				policy.Namespace = tc.namespace
			}
			assert.NoError(t, clients.Create(context.Background(), policy))
			stable, err := SriovStable("operator", clients)
			assert.NoError(t, err)
			assert.Equal(t, tc.stable, stable)
			assert.NoError(t, clients.Delete(context.Background(), policy))
		})
	}
	configDaemon.Status.NumberReady = 0
	_, err = kube.AppsV1().DaemonSets("operator").UpdateStatus(context.Background(), configDaemon, metav1.UpdateOptions{})
	assert.NoError(t, err)
	stable, err = SriovStable("operator", clients)
	assert.NoError(t, err)
	assert.False(t, stable, "a config-daemon rollout must finish before workloads start")
}

func TestSriovStableProviderReadiness(t *testing.T) {
	for _, tc := range []struct {
		name            string
		dra             bool
		configured      bool
		missingProvider bool
		mutateProvider  func(*appsv1.DaemonSet)
		mutateConfig    func(*sriovv1.SriovOperatorConfig)
		stable          bool
	}{
		{name: "DRA with configured VFs and no device plugin", dra: true, configured: true, stable: true},
		{name: "DRA before any policy", dra: true, stable: true},
		{name: "DRA missing before any policy", dra: true, missingProvider: true},
		{name: "DRA missing with configured VFs", dra: true, configured: true, missingProvider: true},
		{name: "DRA pod not ready", dra: true, configured: true, mutateProvider: func(ds *appsv1.DaemonSet) {
			ds.Status.NumberReady--
		}},
		{name: "DRA rollout incomplete", dra: true, configured: true, mutateProvider: func(ds *appsv1.DaemonSet) {
			ds.Status.UpdatedNumberScheduled--
		}},
		{name: "DRA generation stale", dra: true, configured: true, mutateProvider: func(ds *appsv1.DaemonSet) {
			ds.Status.ObservedGeneration--
		}},
		{name: "DRA must also cover unconfigured nodes", dra: true, configured: true, mutateProvider: func(ds *appsv1.DaemonSet) {
			ds.Status.DesiredNumberScheduled = 1
			ds.Status.NumberReady = 1
			ds.Status.UpdatedNumberScheduled = 1
		}},
		{name: "device plugin only covers configured nodes", configured: true, stable: true},
		{name: "device plugin missing with configured VFs", configured: true, missingProvider: true},
		{name: "device plugin unnecessary before any policy", missingProvider: true, stable: true},
		{name: "operator config not ready with no policies", missingProvider: true, mutateConfig: func(c *sriovv1.SriovOperatorConfig) {
			c.Status.Conditions[0].Status = metav1.ConditionFalse
		}},
		{name: "operator config readiness unknown", mutateConfig: func(c *sriovv1.SriovOperatorConfig) {
			c.Status.Conditions[0].Status = metav1.ConditionUnknown
		}},
		{name: "operator config readiness missing", mutateConfig: func(c *sriovv1.SriovOperatorConfig) {
			c.Status.Conditions = nil
		}},
		{name: "operator config readiness stale", missingProvider: true, mutateConfig: func(c *sriovv1.SriovOperatorConfig) {
			c.Status.Conditions[0].ObservedGeneration--
		}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			scheme := runtime.NewScheme()
			require.NoError(t, sriovv1.AddToScheme(scheme))
			config := &sriovv1.SriovOperatorConfig{
				ObjectMeta: metav1.ObjectMeta{Name: consts.DefaultConfigName, Namespace: "operator", Generation: 2},
				Spec: sriovv1.SriovOperatorConfigSpec{
					FeatureGates: map[string]bool{consts.DynamicResourceAllocationFeatureGate: tc.dra},
				},
				Status: sriovv1.SriovOperatorConfigStatus{
					ConditionStatus: sriovv1.ConditionStatus{Conditions: []metav1.Condition{
						{Type: sriovv1.ConditionReady, Status: metav1.ConditionTrue, ObservedGeneration: 2},
					}},
				},
			}
			if tc.mutateConfig != nil {
				tc.mutateConfig(config)
			}
			state := &sriovv1.SriovNetworkNodeState{
				ObjectMeta: metav1.ObjectMeta{Name: "worker-0", Namespace: "operator", Generation: 1},
				Status: sriovv1.SriovNetworkNodeStateStatus{Conditions: []metav1.Condition{
					{Type: sriovv1.ConditionReady, Status: metav1.ConditionTrue, ObservedGeneration: 1},
				}},
			}
			unconfigured := state.DeepCopy()
			unconfigured.Name = "worker-1"
			if tc.configured {
				state.Spec.Interfaces = sriovv1.Interfaces{{Name: "msnicp0"}}
			}
			configDaemon := &appsv1.DaemonSet{
				ObjectMeta: metav1.ObjectMeta{Name: "sriov-network-config-daemon", Namespace: "operator", Generation: 1},
				Status: appsv1.DaemonSetStatus{
					ObservedGeneration: 1, DesiredNumberScheduled: 2, NumberReady: 2, UpdatedNumberScheduled: 2,
				},
			}
			provider := configDaemon.DeepCopy()
			provider.Name = consts.DRADriverDaemonSetName
			if !tc.dra {
				provider.Name = "sriov-device-plugin"
				provider.Status.DesiredNumberScheduled = 1
				provider.Status.NumberReady = 1
				provider.Status.UpdatedNumberScheduled = 1
			}
			if tc.mutateProvider != nil {
				tc.mutateProvider(provider)
			}
			kube := k8sfake.NewSimpleClientset(configDaemon)
			if !tc.missingProvider {
				_, err := kube.AppsV1().DaemonSets("operator").Create(context.Background(), provider, metav1.CreateOptions{})
				require.NoError(t, err)
			}
			clients := &testclient.ClientSet{
				Client:          fake.NewClientBuilder().WithScheme(scheme).WithObjects(config, state, unconfigured).Build(),
				AppsV1Interface: kube.AppsV1(),
			}
			stable, err := SriovStable("operator", clients)
			require.NoError(t, err)
			assert.Equal(t, tc.stable, stable)
		})
	}
}

func TestStateStableRequiresCurrentGeneration(t *testing.T) {
	state := sriovv1.SriovNetworkNodeState{
		ObjectMeta: metav1.ObjectMeta{Generation: 2},
		Status: sriovv1.SriovNetworkNodeStateStatus{Conditions: []metav1.Condition{
			{Type: sriovv1.ConditionReady, Status: metav1.ConditionTrue, ObservedGeneration: 1},
		}},
	}
	stable, err := stateStable(state)
	assert.NoError(t, err)
	assert.False(t, stable)
	state.Status.Conditions[0].ObservedGeneration = 2
	stable, err = stateStable(state)
	assert.NoError(t, err)
	assert.True(t, stable)
	state.Status.Conditions = nil
	state.Status.SyncStatus = "Succeeded"
	stable, err = stateStable(state)
	assert.NoError(t, err)
	assert.False(t, stable, "syncStatus alone must not replace readiness conditions")
}

func init() {
	sriovv1.InitNicIDMapFromList([]string{
		"8086 158b 154c",
		"8086 10c9 10ca",
		"15b3 1015 1016",
	})
}

func TestFindSriovDevices(t *testing.T) {
	nodes := &EnabledNodes{
		Nodes: []string{"worker-0", "worker-1"},
		States: map[string]sriovv1.SriovNetworkNodeState{
			"worker-0": {
				Status: sriovv1.SriovNetworkNodeStateStatus{
					Interfaces: sriovv1.InterfaceExts{
						makeConnectX4LX("eno1np0", "0000:19:00.0"),
						makeConnectX4LX("eno1np1", "0000:19:00.1"),
						makeSfp28("ens3f0", "0000:d8:00.0"),
						makeSfp28("ens3f1", "0000:d8:00.0"),
					},
				},
			},
			"worker-1": {
				Status: sriovv1.SriovNetworkNodeStateStatus{
					Interfaces: sriovv1.InterfaceExts{
						makeConnectX4LX("eno1np0", "0000:19:00.0"),
						makeConnectX4LX("eno1np1", "0000:19:00.1"),
						makeSfp28("ens3f0", "0000:d8:00.0"),
						makeSfp28("ens3f1", "0000:d8:00.0"),
					},
				},
			},
		},
		IsSecureBootEnabled: map[string]bool{
			"worker-0": false,
			"worker-1": true,
		},
	}

	w0, err := nodes.FindSriovDevices("worker-0")
	assert.NoError(t, err)

	w0Names := extractNames(w0)
	assert.Contains(t, w0Names, "eno1np0")
	assert.Contains(t, w0Names, "eno1np1")
	assert.Contains(t, w0Names, "ens3f0")
	assert.Contains(t, w0Names, "ens3f1")

	w1, err := nodes.FindSriovDevices("worker-1")
	assert.NoError(t, err)

	w1Names := extractNames(w1)
	// worker-1 has SecureBoot enabled
	assert.NotContains(t, w1Names, "eno1np0")
	assert.NotContains(t, w1Names, "eno1np1")
	assert.Contains(t, w1Names, "ens3f0")
	assert.Contains(t, w1Names, "ens3f1")
}

func TestFindSriovDevicesFilteredByEnv(t *testing.T) {
	nodes := &EnabledNodes{
		Nodes: []string{"worker-0"},
		States: map[string]sriovv1.SriovNetworkNodeState{
			"worker-0": {
				Status: sriovv1.SriovNetworkNodeStateStatus{
					Interfaces: sriovv1.InterfaceExts{
						makeConnectX4LX("eno1np0", "0000:19:00.0"),
						makeConnectX4LX("eno1np1", "0000:19:00.1"),
					},
				},
			},
		},
		IsSecureBootEnabled: map[string]bool{
			"worker-0": false,
		},
	}

	originalValue := os.Getenv("SRIOV_NODE_AND_DEVICE_NAME_FILTER")
	defer os.Setenv("SRIOV_NODE_AND_DEVICE_NAME_FILTER", originalValue)

	os.Setenv("SRIOV_NODE_AND_DEVICE_NAME_FILTER", ".*:eno1np1")
	w0, err := nodes.FindSriovDevices("worker-0")
	assert.NoError(t, err)
	w0Names := extractNames(w0)
	assert.NotContains(t, w0Names, "eno1np0")
	assert.Contains(t, w0Names, "eno1np1")

	os.Setenv("SRIOV_NODE_AND_DEVICE_NAME_FILTER", ".*:eno1.*")
	w0, err = nodes.FindSriovDevices("worker-0")
	assert.NoError(t, err)
	w0Names = extractNames(w0)
	assert.Contains(t, w0Names, "eno1np0")
	assert.Contains(t, w0Names, "eno1np1")
}

func TestFindSriovDevicesFilteredByEnvOnDifferentNode(t *testing.T) {
	nodes := &EnabledNodes{
		Nodes: []string{"worker-0"},
		States: map[string]sriovv1.SriovNetworkNodeState{
			"worker-0": {
				Status: sriovv1.SriovNetworkNodeStateStatus{
					Interfaces: sriovv1.InterfaceExts{
						makeConnectX4LX("eno1", "0000:19:00.0"),
						makeConnectX4LX("eno2", "0000:19:00.1"),
					},
				},
			},
			"worker-1": {
				Status: sriovv1.SriovNetworkNodeStateStatus{
					Interfaces: sriovv1.InterfaceExts{
						makeConnectX4LX("eno1", "0000:19:00.0"),
						makeConnectX4LX("eno2", "0000:19:00.1"),
					},
				},
			},
		},
		IsSecureBootEnabled: map[string]bool{
			"worker-0": false,
		},
	}

	originalValue := os.Getenv("SRIOV_NODE_AND_DEVICE_NAME_FILTER")
	defer os.Setenv("SRIOV_NODE_AND_DEVICE_NAME_FILTER", originalValue)
	os.Setenv("SRIOV_NODE_AND_DEVICE_NAME_FILTER", "worker-0:eno1|worker-1:eno2")

	w0, err := nodes.FindSriovDevices("worker-0")
	assert.NoError(t, err)
	w0Names := extractNames(w0)
	assert.Contains(t, w0Names, "eno1")
	assert.NotContains(t, w0Names, "eno2")

	w1, err := nodes.FindSriovDevices("worker-1")
	assert.NoError(t, err)
	w1Names := extractNames(w1)
	assert.NotContains(t, w1Names, "eno1")
	assert.Contains(t, w1Names, "eno2")
}

func makeConnectX4LX(name, pci string) sriovv1.InterfaceExt {
	return sriovv1.InterfaceExt{
		Vendor: "15b3", DeviceID: "1015", Driver: "mlx5_core",
		Name: name, TotalVfs: 8, PciAddress: pci,
	}
}

func makeSfp28(name, pci string) sriovv1.InterfaceExt {
	return sriovv1.InterfaceExt{
		Vendor: "8086", DeviceID: "158b", Driver: "i40e",
		Name: name, TotalVfs: 64, PciAddress: pci,
	}
}

func extractNames(in []*sriovv1.InterfaceExt) []string {
	ret := make([]string, 0, len(in))
	for _, intf := range in {
		ret = append(ret, intf.Name)
	}
	return ret
}

func TestNativeDeviceFilterAndSwitchdevDriverList(t *testing.T) {
	t.Setenv(NodeAndDeviceNameFilterEnvVar, "^worker:sriovtest0$")
	n := &EnabledNodes{Nodes: []string{"worker"}, States: map[string]sriovv1.SriovNetworkNodeState{"worker": {
		Status: sriovv1.SriovNetworkNodeStateStatus{Interfaces: sriovv1.InterfaceExts{
			{Name: "msnicp0", Driver: "mock_smartnic_pf", Vendor: "8086", DeviceID: "10c9", TotalVfs: 7},
			{Name: "eth1", Driver: "igb", Vendor: "8086", DeviceID: "10c9", TotalVfs: 7},
			{Name: "sriovtest0", Driver: "igb", Vendor: "8086", DeviceID: "10c9", TotalVfs: 7},
		}},
	}}}
	_, devices, err := n.FindSriovDevicesAndNode()
	assert.NoError(t, err)
	assert.Equal(t, []string{"sriovtest0"}, extractNames(devices))
	assert.Equal(t, VirtualCluster(), IsPFDriverSupported("mock_smartnic_pf"))
	assert.Equal(t, VirtualCluster(), IsVFDriverSupported("mock_smartnic_vf"))
	if VirtualCluster() {
		assert.ElementsMatch(t, append([]string{"mlx5_core", "ice", "mock_smartnic_pf"}, softwareSwitchdevDriverForTest()...), supportedSwitchdevDrivers)
	} else {
		assert.ElementsMatch(t, append([]string{"mlx5_core", "ice"}, softwareSwitchdevDriverForTest()...), supportedSwitchdevDrivers)
	}
}

func TestDefaultRouteInterfaceMatchesExactDevice(t *testing.T) {
	routes := []string{"default via 192.0.2.1 dev eth10", "default via fe80::1 dev eno1 proto ra", "192.0.2.0/24 dev eth1"}
	assert.True(t, IsDefaultRouteInterface("eth10", routes))
	assert.True(t, IsDefaultRouteInterface("eno1", routes))
	assert.False(t, IsDefaultRouteInterface("eth1", routes))
	assert.False(t, IsDefaultRouteInterface("eth2", []string{"", "default"}))
}

func TestUnusedSriovLinkRequiresCarrierOnlyForTraffic(t *testing.T) {
	down := "2: eno1: <NO-CARRIER,BROADCAST,MULTICAST,UP> mtu 1500 state DOWN"
	up := "2: eno1: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 state UP"
	assert.True(t, isUnusedSriovLink(down, false), "legacy configuration tests may use disconnected PFs")
	assert.False(t, isUnusedSriovLink(down, true), "switchdev traffic requires an active carrier")
	assert.True(t, isUnusedSriovLink(up, true))
	assert.False(t, isUnusedSriovLink(up+" master ovs-system", true), "the primary OVS port must stay excluded")
}

func TestSoftwareSriovDeviceSelection(t *testing.T) {
	if os.Getenv("CLUSTER_HAS_SOFTWARE_SRIOV") != "true" {
		t.Skip("run with CLUSTER_HAS_SOFTWARE_SRIOV=true to exercise software discovery")
	}
	t.Setenv(NodeAndDeviceNameFilterEnvVar, "^worker:sriov0$")
	sriovv1.InitNicIDMapFromList([]string{"8086 10c9 10ca", "e1a5 1000 100e"})
	defer sriovv1.InitNicIDMapFromList([]string{"8086 158b 154c", "8086 10c9 10ca", "15b3 1015 1016"})
	n := &EnabledNodes{Nodes: []string{"worker"}, States: map[string]sriovv1.SriovNetworkNodeState{"worker": {
		Status: sriovv1.SriovNetworkNodeStateStatus{Interfaces: sriovv1.InterfaceExts{
			{Name: "old", Driver: "igb", Vendor: "8086", DeviceID: "10c9", TotalVfs: 7},
			{Name: "sriov0", Driver: "kubevirtci-e1000-pf", Vendor: "e1a5", DeviceID: "1000", TotalVfs: 7},
		}},
	}}}
	node, devices, err := n.FindSriovDevicesAndNode()
	require.NoError(t, err)
	assert.Equal(t, "worker", node)
	assert.Equal(t, []string{"sriov0"}, extractNames(devices))
	node, nic := n.FindOneVfioSriovDevice()
	assert.Equal(t, "worker", node)
	assert.Equal(t, "sriov0", nic.Name)
	assert.True(t, IsVFDriverSupported("kubevirtci-e1000-vf"))
	assert.Contains(t, supportedSwitchdevDrivers, "kubevirtci-e1000-pf")
}

func softwareSwitchdevDriverForTest() []string {
	if os.Getenv("CLUSTER_HAS_SOFTWARE_SRIOV") == "true" {
		return []string{"kubevirtci-e1000-pf"}
	}
	return nil
}
