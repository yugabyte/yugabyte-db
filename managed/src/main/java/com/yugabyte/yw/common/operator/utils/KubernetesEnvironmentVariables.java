package com.yugabyte.yw.common.operator.utils;

public class KubernetesEnvironmentVariables {
  public static final String kubernetesServiceHost = "KUBERNETES_SERVICE_HOST";
  public static final String kubernetesServicePort = "KUBERNETES_SERVICE_PORT";
  public static final String podName = "POD_NAME";
  public static final String podNamespace = "POD_NAMESPACE";
  public static final String pvcName = "PVC_NAME";
  // Downward API value of the prometheus container's memory request; 0 when it has none.
  public static final String prometheusMemoryRequestBytes = "PROMETHEUS_MEMORY_REQUEST_BYTES";

  public static String getServiceHost() {
    return System.getenv(KubernetesEnvironmentVariables.kubernetesServiceHost);
  }

  public static String getServicePort() {
    return System.getenv(KubernetesEnvironmentVariables.kubernetesServicePort);
  }

  public static String getPodName() {
    return System.getenv(KubernetesEnvironmentVariables.podName);
  }

  public static String getPodNamespace() {
    return System.getenv(KubernetesEnvironmentVariables.podNamespace);
  }

  public static String getPvcName() {
    return System.getenv(KubernetesEnvironmentVariables.pvcName);
  }

  /** The prometheus container's memory request, or -1 when the chart doesn't set the variable. */
  public static long getPrometheusMemoryRequestBytes() {
    String value = System.getenv(prometheusMemoryRequestBytes);
    if (value == null || value.isBlank()) {
      return -1;
    }
    try {
      return Long.parseLong(value.trim());
    } catch (NumberFormatException e) {
      return -1;
    }
  }

  public static boolean isYbaRunningInKubernetes() {
    return getServiceHost() != null && getServicePort() != null;
  }
}
