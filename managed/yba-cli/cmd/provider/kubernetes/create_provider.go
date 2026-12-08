/*
 * Copyright (c) YugabyteDB, Inc.
 */

package kubernetes

import (
	"path/filepath"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/provider/providerutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"gopkg.in/yaml.v2"
)

// createK8sProviderCmd represents the provider command
var createK8sProviderCmd = &cobra.Command{
	Use:     "create",
	Aliases: []string{"add"},
	Short:   "Create a Kubernetes YugabyteDB Anywhere provider",
	Long:    "Create a Kubernetes provider in YugabyteDB Anywhere",
	Example: `yba provider k8s create -n <provider-name> --type gke \
	--pull-secret-file <pull-secret-file-path> \
	--region region-name=us-west1 \
	--zone zone-name=us-west1-b::region-name=us-west1::storage-class=<storage-class>::overrides-file-path=<overrides-file-path> \
	--zone zone-name=us-west1-a::region-name=us-west1::storage-class=<storage-class> \
	--zone zone-name=us-west1-c::region-name=us-west1::storage-class=<storage-class>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		providerNameFlag, err := cmd.Flags().GetString("name")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		if len(providerNameFlag) == 0 {
			cmd.Help()
			logrus.Fatalln(
				formatter.Colorize("No provider name found to create\n", formatter.RedColor))
		}
		regions, err := cmd.Flags().GetStringArray("region")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		zones, err := cmd.Flags().GetStringArray("zone")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		if err := providerutil.ValidateCreateZoneRegions(regions, zones); err != nil {
			logrus.Fatalln(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		providerName, err := cmd.Flags().GetString("name")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		providerCode := util.K8sProviderType

		airgapInstall, err := cmd.Flags().GetBool("airgap-install")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}

		providerType, err := cmd.Flags().GetString("type")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}

		imageRegistry, err := cmd.Flags().GetString("image-registry")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}

		pullSecretFilePath, err := cmd.Flags().GetString("pull-secret-file")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}

		// Without a pull secret the fields stay nil: YBA tries to write a pull secret file
		// whenever it is sent a name, even an empty one.
		var pullSecretContent, pullSecretName, kubernetesImagePullSecretName *string
		if !util.IsEmptyString(pullSecretFilePath) {
			logrus.Debug("Reading Kubernetes Pull Secret\n")
			content := util.YAMLtoString(pullSecretFilePath)

			var kubernetesPullSecretYAML util.KubernetesPullSecretYAML

			// Unmarshal YAML string into struct
			if err := yaml.Unmarshal([]byte(content), &kubernetesPullSecretYAML); err != nil {
				logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
			}

			imagePullSecretName := ""
			if kubernetesPullSecretYAML.Metadata != nil {
				imagePullSecretName = kubernetesPullSecretYAML.Metadata.Name
			}
			pullSecretContent = util.GetStringPointer(content)
			pullSecretName = util.GetStringPointer(filepath.Base(pullSecretFilePath))
			kubernetesImagePullSecretName = util.GetStringPointer(imagePullSecretName)
		}

		configFilePath, err := cmd.Flags().GetString("kubeconfig-file")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}

		var configContent string
		if len(configFilePath) > 0 {
			logrus.Debug("Reading Kube Config\n")
			configContent = util.YAMLtoString(configFilePath)
		}

		storageClass, err := cmd.Flags().GetString("storage-class")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}

		regions, err := cmd.Flags().GetStringArray("region")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}

		zones, err := cmd.Flags().GetStringArray("zone")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}

		requestBody := ybaclient.Provider{
			Code:    util.GetStringPointer(providerCode),
			Name:    util.GetStringPointer(providerName),
			Regions: buildK8sRegions(regions, zones),
			Details: &ybaclient.ProviderDetails{
				AirGapInstall: util.GetBoolPointer(airgapInstall),
				CloudInfo: &ybaclient.CloudInfo{
					Kubernetes: &ybaclient.KubernetesInfo{
						KubernetesImageRegistry: util.GetStringPointer(imageRegistry),
						KubernetesProvider: util.GetStringPointer(
							strings.ToLower(providerType)),
						KubernetesPullSecretContent:   pullSecretContent,
						KubernetesPullSecretName:      pullSecretName,
						KubernetesImagePullSecretName: kubernetesImagePullSecretName,
						KubernetesStorageClass:        util.GetStringPointer(storageClass),
						KubeConfigContent:             util.GetStringPointer(configContent),
					},
				},
			},
		}

		rTask, response, err := authAPI.CreateProvider().
			CreateProviderRequest(requestBody).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Provider: Kubernetes", "Create")
		}

		providerutil.WaitForCreateProviderTask(
			authAPI, providerName, rTask, providerCode)
	},
}

func init() {
	createK8sProviderCmd.Flags().SortFlags = false

	createK8sProviderCmd.Flags().String("type", "",
		"[Required] Kubernetes cloud type. Allowed values: aks, eks, gke, custom.")
	createK8sProviderCmd.MarkFlagRequired("type")
	createK8sProviderCmd.Flags().String("image-registry", "quay.io/yugabyte/yugabyte",
		"[Optional] Kubernetes Image Registry.")

	createK8sProviderCmd.Flags().String("pull-secret-file", "",
		"[Optional] Kuberenetes Pull Secret File Path. Required when the image registry "+
			"is private, such as the default quay.io/yugabyte/yugabyte.")

	createK8sProviderCmd.Flags().String("kubeconfig-file", "",
		"[Optional] Kuberenetes Config File Path.")

	createK8sProviderCmd.Flags().String("storage-class", "",
		"[Optional] Kubernetes Storage Class.")

	createK8sProviderCmd.Flags().StringArray("region", []string{},
		"[Required] Region associated with the Kubernetes provider. Minimum number of required "+
			"regions = 1. Provide the following double colon (::) separated fields as key-value pairs: "+
			"\"region-name=<region-name>::"+
			"config-file-path=<path-for-the-kubernetes-region-config-file>::"+
			"storage-class=<storage-class>::"+
			"cert-manager-cluster-issuer=<cert-manager-cluster-issuer>::"+
			"cert-manager-issuer=<cert-manager-issuer>::domain=<domain>::namespace=<namespace>::"+
			"pod-address-template=<pod-address-template>::"+
			"overrides-file-path=<path-for-file-contanining-overrides>\". "+
			formatter.Colorize("Region name is a required key-value.",
				formatter.GreenColor)+
			" Config File Path, Storage Class, Cert Manager"+
			" Cluster Issuer, Cert Manager Issuer, Domain, Namespace, Pod Address Template and"+
			" Overrides File Path are optional. "+
			"Each region needs to be added using a separate --region flag.")

	createK8sProviderCmd.Flags().StringArray("zone", []string{},
		"[Required] Zone associated to the Kubernetes Region defined. "+
			"Provide the following double colon (::) separated fields as key-value pairs: "+
			"\"zone-name=<zone-name>::region-name=<region-name>::"+
			"config-file-path=<path-for-the-kubernetes-region-config-file>::"+
			"storage-class=<storage-class>::"+
			"cert-manager-cluster-issuer=<cert-manager-cluster-issuer>::"+
			"cert-manager-issuer=<cert-manager-issuer>::domain=<domain>::namespace=<namespace>::"+
			"pod-address-template=<pod-address-template>::"+
			"overrides-file-path=<path-for-file-contanining-overrides>\". "+
			formatter.Colorize("Zone name and Region name are required values. ",
				formatter.GreenColor)+
			" Config File Path, Storage Class, Cert Manager"+
			" Cluster Issuer, Cert Manager Issuer, Domain, Namespace, Pod Address Template and"+
			" Overrides File Path are optional. "+
			"Each --region definition "+
			"must have atleast one corresponding --zone definition. Multiple --zone definitions "+
			"can be provided per region."+
			"Each zone needs to be added using a separate --zone flag.")
	createK8sProviderCmd.Flags().Bool("airgap-install", false,
		"[Optional] Do YugabyteDB nodes have access to public internet to download packages.")
}

func buildK8sRegions(
	regionStrings,
	zoneStrings []string) (res []ybaclient.Region) {
	if len(regionStrings) == 0 {
		logrus.Fatalln(
			formatter.Colorize("Atleast one region is required per provider.\n",
				formatter.RedColor))
	}
	for _, regionString := range regionStrings {
		region := providerutil.BuildRegionMapFromString(regionString, "")
		var configContent string
		if filePath, ok := region["config-file-path"]; ok {
			if !util.IsEmptyString(filePath) {
				logrus.Debug("Reading Region Kube Config\n")
				configContent = util.YAMLtoString(filePath)
			}
		}

		var overrides string
		if filePath, ok := region["overrides-file-path"]; ok {
			if !util.IsEmptyString(filePath) {
				logrus.Debug("Reading Region Kubernetes Overrides\n")
				overrides = util.YAMLtoString(filePath)
			}
		}

		zones := buildK8sZones(zoneStrings, region["name"])
		r := ybaclient.Region{
			Code: util.GetStringPointer(region["name"]),
			Name: util.GetStringPointer(region["name"]),
			Details: &ybaclient.RegionDetails{
				CloudInfo: &ybaclient.RegionCloudInfo{
					Kubernetes: &ybaclient.KubernetesRegionInfo{
						CertManagerClusterIssuer: util.GetStringPointer(
							region["cert-manager-cluster-issuer"],
						),
						CertManagerIssuer: util.GetStringPointer(
							region["cert-manager-issuer"],
						),
						KubeConfigContent: util.GetStringPointer(configContent),
						KubeDomain:        util.GetStringPointer(region["domain"]),
						KubeNamespace:     util.GetStringPointer(region["namespace"]),
						KubePodAddressTemplate: util.GetStringPointer(
							region["pod-address-template"],
						),
						KubernetesStorageClass: util.GetStringPointer(region["storage-class"]),
						Overrides:              util.GetStringPointer(overrides),
					},
				},
			},
			Zones: zones,
		}
		res = append(res, r)
	}
	return res
}

func buildK8sZones(
	zoneStrings []string,
	regionName string) (res []ybaclient.AvailabilityZone) {
	for _, zoneString := range zoneStrings {
		zone := providerutil.BuildZoneMapFromString(zoneString, "")

		var configContent string
		if filePath, ok := zone["config-file-path"]; ok {
			if !util.IsEmptyString(filePath) {
				logrus.Debug("Reading Region Kube Config\n")
				configContent = util.YAMLtoString(filePath)
			}
		}

		var overrides string
		if filePath, ok := zone["overrides-file-path"]; ok {
			if !util.IsEmptyString(filePath) {
				logrus.Debug("Reading Region Kubernetes Overrides\n")
				overrides = util.YAMLtoString(filePath)
			}
		}

		if strings.Compare(zone["region-name"], regionName) == 0 {
			z := ybaclient.AvailabilityZone{
				Code: util.GetStringPointer(zone["name"]),
				Name: zone["name"],
				Details: &ybaclient.AvailabilityZoneDetails{
					CloudInfo: &ybaclient.AZCloudInfo{
						Kubernetes: &ybaclient.KubernetesRegionInfo{
							CertManagerClusterIssuer: util.GetStringPointer(
								zone["cert-manager-cluster-issuer"],
							),
							CertManagerIssuer: util.GetStringPointer(
								zone["cert-manager-issuer"],
							),
							KubeConfigContent: util.GetStringPointer(configContent),
							KubeDomain:        util.GetStringPointer(zone["domain"]),
							KubeNamespace:     util.GetStringPointer(zone["namespace"]),
							KubePodAddressTemplate: util.GetStringPointer(
								zone["pod-address-template"],
							),
							KubernetesStorageClass: util.GetStringPointer(zone["storage-class"]),
							Overrides:              util.GetStringPointer(overrides),
						},
					},
				},
			}
			res = append(res, z)
		}
	}
	if len(res) == 0 {
		logrus.Fatalln(
			formatter.Colorize("Atleast one zone is required per region.\n",
				formatter.RedColor))
	}
	return res
}
