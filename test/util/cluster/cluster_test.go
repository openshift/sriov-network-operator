package cluster

import (
	"context"
	"errors"
	"os"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	typedcorev1 "k8s.io/client-go/kubernetes/typed/core/v1"

	sriovv1 "github.com/k8snetworkplumbingwg/sriov-network-operator/api/v1"
	testclient "github.com/k8snetworkplumbingwg/sriov-network-operator/test/util/client"
)

func init() {
	sriovv1.InitNicIDMapFromList([]string{
		"8086 158b 154c",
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

type fakeNodeClient struct {
	typedcorev1.CoreV1Interface
	typedcorev1.NodeInterface
	nodes *corev1.NodeList
	err   error
}

func (c *fakeNodeClient) Nodes() typedcorev1.NodeInterface { return c }

func (c *fakeNodeClient) List(context.Context, metav1.ListOptions) (*corev1.NodeList, error) {
	return c.nodes, c.err
}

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
		{name: "matching MachineConfigs without state", ready: corev1.ConditionTrue, stable: true, annotations: map[string]string{
			"machineconfiguration.openshift.io/currentConfig": "rendered-worker-new",
			"machineconfiguration.openshift.io/desiredConfig": "rendered-worker-new",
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
			kube := &fakeNodeClient{nodes: &corev1.NodeList{Items: []corev1.Node{*node}}}
			clients := &testclient.ClientSet{CoreV1Interface: kube}
			stable, err := IsClusterStable(clients)
			require.NoError(t, err)
			assert.Equal(t, tc.stable, stable)
		})
	}
}

func TestIsClusterStableListError(t *testing.T) {
	listErr := errors.New("node list failed")
	clients := &testclient.ClientSet{CoreV1Interface: &fakeNodeClient{err: listErr}}
	stable, err := IsClusterStable(clients)
	require.ErrorIs(t, err, listErr)
	assert.False(t, stable)
}
