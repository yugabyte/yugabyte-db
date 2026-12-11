---
title: Scrape metrics from universe nodes
headerTitle: Scrape metrics from universe nodes
linkTitle: Scrape nodes
description: Export universe metrics to your own Prometheus instance
headcontent: Scrape from universe nodes directly
menu:
  stable_yugabyte-platform:
    parent: prometheus-custom
    identifier: prometheus-scrape
    weight: 20
type: docs
---

Your independent Prometheus instance will scrape data from database nodes directly (in the case of VM-based universes) or scrape data from a Kubernetes Prometheus Operator Service Monitor (in the case of K8s-based universes). This data scraping runs in parallel to and independently from the YugabyteDB Anywhere-embedded Prometheus.

{{< tabpane text=true >}}

  {{% tab header="Cloud or on-premises universe" lang="Virtual machines" %}}

Every node of a YugabyteDB universe exports granular time series metrics. The metrics are formatted in both Prometheus exposition format or JSON for seamless integration with Prometheus.

**Prometheus format**

View YB-TServer metrics in Prometheus format in the browser or via the CLI using the following command:

```sh
curl <node IP>:9000/prometheus-metrics
```

View YB-Master server metrics in Prometheus format in the browser or via the CLI using the following command:

```sh
curl <node IP>:7000/prometheus-metrics
```

**JSON format**

The YugabyteDB Anywhere API can expose the health check results as a JSON blob. You can view YB-TServer metrics in JSON format in the browser or via the CLI using the following command:

```sh
curl <node IP>:9000/metrics
```

Using this API to retrieve health check alerts would require you to first parse the JSON, and then do some text parsing afterward to scrape the metrics from each field.

  {{% /tab %}}

  {{% tab header="Kubernetes universe" lang="Kubernetes universe" %}}

The [Prometheus Operator](https://prometheus-operator.dev) should be installed on your Kubernetes universe. To verify that it is running, use the following command:

```sh
kubectl get pods -n kube-prometheus-stack kube-prometheus-stack-operator-5577f9747-hqzbw
```

```output
NAME                                             READY   STATUS    RESTARTS   AGE
kube-prometheus-stack-operator-5577f9747-hqzbw   1/1     Running   0          4d19h
```

To use a custom Prometheus instance with a universe on Kubernetes, Add the following configuration to the [Kubernetes Overrides](../../../scale-deployments/edit-helm-overrides/):

```yaml
serviceMonitor:
  enabled: true
  extraLabels:
    release: prom
```

This enables a service monitor and adds an extra label `release: prom`, which is required by the Prometheus Operator to discover the service monitor.

To verify the configuration:

1. Access your Prometheus dashboard.

1. Navigate to the **Service Discovery** page and search for the name of your universe.

    The service monitor for your YugabyteDB Anywhere universe should be listed.

    ![Prometheus Service Discovery](/images/yp/alerts-monitoring/prometheus-service-discovery.png)

To view metrics, use Prometheus queries. For sample queries, refer to [Analyze key metrics](../../../../explore/observability/prometheus-integration/#analyze-key-metrics).

  {{% /tab %}}

{{< /tabpane >}}

## Node exporter

On YugabyteDB Anywhere v2026.2.0.0 and later, node_exporter (port 9300 unless the provider sets another port) serves HTTPS when the universe uses node-to-node encryption and every node runs the user-level unit. The server certificate is the node certificate, TLS 1.2 or later is required, and no client certificate is required. YB-Master port 7000 and YB-TServer port 9000 are unchanged. Refer to [Node exporter](../../../security/enable-encryption-in-transit/#node-exporter).

node_exporter keeps serving HTTP until that switch, and YugabyteDB Anywhere then switches every node at once. Before the move, add an HTTPS scrape next to the existing HTTP scrape. Drop the HTTP scrape after the universe has switched. An HTTPS-only scraper fails the TLS handshake for the whole move.

The following is an example HTTPS scrape job:

```yaml
- job_name: node-https
  scheme: https
  tls_config:
    ca_file: <path-to-universe-root-ca.crt>
  static_configs:
    - targets: ['<node_ip>:9300']
```
