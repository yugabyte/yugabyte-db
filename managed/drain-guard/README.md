# drain-guard

Validating admission webhook that gates evictions of one YugabyteDB universe's
tserver and master pods, so node drains never take down more than the universe can tolerate,
across all of the universe's Kubernetes clusters. This is Phase 1 of the design: no leader
blacklisting and no pod watchers.

## How a request is decided

1. Requests that are not a pod eviction, pods whose name does not match
   `--guarded-pod-name-regex`, pods already terminating, and dry runs are allowed without a
   check. A pod that matches the regex but whose name has no `yb-master` or `yb-tserver`
   part is denied, since its server type, and so its checks, cannot be known.
2. A new eviction is refused while another guarded pod in the namespace is terminating or not
   Ready: pods deleted directly or restarted by a rolling update never reach the webhook, and
   their servers look healthy until they have shut down. This is the first part of the safety
   check below, so a refusal is cached like any other failed check, and a retry of an
   eviction already approved is not refused. It needs `list` on pods, and does not see pods
   in other Kubernetes clusters.
3. The webhook takes the universe-wide lock: one row in the `drain_lock` table
   (see [migrations/](migrations/README.md)), expiring after `--lock-ttl` (45s) by the database
   clock. An unexpired row held by another pod denies the request: "Already locked by other
   eviction". A YBA task that takes pods down holds the same row as a lease while it runs
   (see [migrations/](migrations/README.md#yba-task-lease)), which denies with "Locked by YBA
   task".
4. The lock holder lists the servers of the pod's type from the master web endpoints
   `/api/v1/tablet-servers` or `/api/v1/masters` and finds the pod's server by the host built
   from `--pod-address-template`. It refuses if fewer than `--tserver-min-available` or
   `--master-min-available` other servers of that type are available: ALIVE and, for a
   tserver, with its last heartbeat within `--heartbeat-timeout`. For a tserver it then
   refuses while `/api/v1/tablet-under-replication` lists any tablet, whatever the minimum.
   That includes a tablet missing only a read replica, since DB versions before 2026.2 don't
   say which placement is missing one. The master counts RUNNING and UNKNOWN
   replicas as running (a config change leaves a replica UNKNOWN until it heartbeats), so
   once a restarted tserver's tablet report has reached the master this covers a tserver
   that is ALIVE while its tablets still bootstrap, which
   `are_nodes_safe_to_take_down` lets through with RF 5 as long as a majority of the
   target's replicas are healthy elsewhere. Tablets of system tables are not listed. Last it
   runs `yb-admin are_nodes_safe_to_take_down` on the server's UUID. A pod whose host matches no
   server is an error, which usually means the template does not match how the universe
   registers its servers.
5. If the check finishes within `--validation-wait` (20s), the result is returned. Otherwise
   the request is denied with "Validation in progress" and the check keeps running; its result
   is recorded in the row and answers retries of the same eviction (same pod UID) until the row
   expires. A pass answers them only for `--lock-ttl` after it was allowed: a later retry,
   e.g. after a PodDisruptionBudget denied the eviction, runs the check again under the same
   lock, since the universe may have changed. If drain-guard dies, the row expires.
6. A pass records the server and keeps the row for up to `--eviction-settle-timeout` (7m).
   The master reports an evicted server healthy while its pod shuts down (up to the
   termination grace period) and until its heartbeats time out (`tserver_unresponsive_timeout_ms`,
   60s), so another pod's check would pass with both servers about to be down. Evictions of
   other pods are denied with "Waiting for the previously evicted server to go down" until
   the master lists that server, found by its recorded UUID, not ALIVE or restarted since the
   eviction was allowed; or, with its UUID no longer listed, a different ALIVE server at its
   host. A master's restart is a change of its `instance_seqno`, recorded with the pass, and a
   tserver's a change of the `start_time_us` that `/api/v1/tablet-servers` reports from 2026.2.
   Before 2026.2, a tserver counts as restarted when its uptime plus its heartbeat age plus
   `--uptime-report-lag` is below the time since the eviction was allowed.
   A server that can't be found either way, e.g. after a host naming mismatch, keeps the row
   until the settle timeout. Once settled, the row is released. From then on the checks count
   the server as down, and `are_nodes_safe_to_take_down` refuses until its replicas have
   caught up.

Denials use HTTP 429, which `kubectl drain` and node autoscalers retry, as they do for a
PodDisruptionBudget. Any error (database, master web endpoints, yb-admin, Kubernetes API)
denies.

## Webhook registration

drain-guard assumes this registration, which the `yb-drain-guard` chart creates per
universe:

```yaml
apiVersion: admissionregistration.k8s.io/v1
kind: ValidatingWebhookConfiguration
metadata:
  name: <namespace>-<name>      # <name> is the drain-guard Helm release
webhooks:
  - name: eviction.drain-guard.yugabyte.com
    admissionReviewVersions: ["v1"]
    clientConfig:
      service: {name: <name>, namespace: <namespace>, path: /validate, port: 443}
      caBundle: <webhook CA>
    rules:
      - operations: ["CREATE"]
        apiGroups: [""]
        apiVersions: ["v1"]
        resources: ["pods/eviction"]
        scope: Namespaced
    matchPolicy: Equivalent     # also policy/v1beta1 evictions
    namespaceSelector:
      matchLabels: {kubernetes.io/metadata.name: <namespace>}
    matchConditions:            # Kubernetes 1.28+ only
      - name: target-master-or-tserver
        expression: "request.name.matches('<--guarded-pod-name-regex>')"
      - name: not-dry-run
        expression: "!request.dryRun"
    sideEffects: NoneOnDryRun   # the lock is not taken for dry runs
    timeoutSeconds: 30          # drain-guard answers within --request-deadline (25s)
    failurePolicy: Fail         # an unreachable webhook blocks rather than allows
```

Before Kubernetes 1.28 there are no `matchConditions`, so every eviction in the namespace
reaches drain-guard and `--guarded-pod-name-regex` is what keeps another universe's pods
out. The same regex picks the pods for the other-pod check and, with `--db-auth=local`,
the tserver pod that runs the lock queries, so it is required and must match only this
universe's pods: with several universes in one namespace, a pattern that accepts any
release prefix would refuse evictions because of another universe's pods and could run the
lock queries against another universe's database.

Pod deletes are not gated, so StatefulSet rolling updates and YBA's own pod restarts are
never blocked. `kubectl delete pod` and `kubectl drain --disable-eviction` bypass
drain-guard.

## Configuration

Every flag can also be set with a `DG_` environment variable, e.g. `--universe-id` as
`DG_UNIVERSE_ID`.

| Flag | Default | |
|---|---|---|
| `--universe-id` | | Universe UUID (required) |
| `--cluster` | | Name of this Kubernetes cluster, e.g. `aws-london` (required). Recorded in the lock row; logs are tagged `<cluster>/<webhook pod name>` |
| `--listen` | `:8443` | HTTPS listen address |
| `--guarded-pod-name-regex` | | Names of this universe's master and tserver pods (required), scoped to its release prefixes, e.g. `^(ybu1-us-west1-a-xlkb-\|ybu1-us-west1-b-ylkb-)?yb-(master\|tserver)(-[0-9]+)?-[0-9]+$`; the same expression as the webhook's `matchConditions`. The pod's type comes from the `yb-master`/`yb-tserver` part of its name |
| `--pod-address-template` | `{pod_name}.{service_name}.{namespace}.svc.{cluster_domain}` | Host of a pod's server, as YBA's zone setting `KUBE_POD_ADDRESS_TEMPLATE`. Tservers are matched by the host `/api/v1/tablet-servers` lists them by: the broadcast host if set, else the HTTP host. Masters are matched against their private RPC, broadcast and HTTP hosts. With MCS, Istio or a service per pod the server binds RPC to the pod IP and the FQDN is only its broadcast address. `{service_name}` is the pod's subdomain (its headless service). For MCS, put the cluster's membership name in the template, e.g. `{pod_name}.yb-asia-south1.{service_name}.{namespace}.svc.{cluster_domain}` |
| `--cluster-domain` | `cluster.local` | Fills `{cluster_domain}`, as YBA's zone setting `KUBE_DOMAIN`; `clusterset.local` for MCS |
| `--master-rpc-addresses` | | Master RPC `host:port` list for yb-admin (required) |
| `--yb-admin` | `/home/yugabyte/bin/yb-admin` | yb-admin binary |
| `--yb-admin-certs-dir` | | yb-admin `--certs_dir_name`; empty when node-to-node TLS is off |
| `--master-http-addresses` | | Master web server list for listing servers (required), tried in order, each for at most 5s. A `host:port` entry is used over HTTP; write `https://host:port` when the master web server uses TLS, since it redirects plain HTTP to HTTPS only with `webserver_redirect_http_to_https` (off by default). Certificates are not verified. A follower forwards `/api/v1/tablet-servers` and `/api/v1/tablet-under-replication` to the leader; `/api/v1/masters` is answered by whichever master replies first |
| `--db-hosts` | | YSQL `host:port` list for the lock database (required unless `--db-auth=local`) |
| `--db-local-socket` | | YSQL Unix socket file in a tserver pod, a glob since the directory is named after the pod's address, e.g. `/tmp/.yb.*:5433/.s.PGSQL.5433`; required with `--db-auth=local`. Each lock query runs with `ysqlsh` in a ready `yb-tserver` container of `--db-exec-namespace` (pods matching `--guarded-pod-name-regex`) through `pods/exec`, instead of connecting to `--db-hosts`. Each query runs in one pod, starting from the next one on each call; once its exec stream has started, a failure is not retried in another pod, because the statement may already have run, so the eviction is denied and its retry goes to the next pod. Needs RBAC `list` on `pods` and `create` on `pods/exec` in that namespace. The password goes over stdin, not in the exec request |
| `--db-exec-namespace` | | Namespace of the tserver pods; required with `--db-auth=local` |
| `--db-name`, `--db-user` | `yb_drain_guard`, `drain_guard` | |
| `--db-password-file` | `/opt/drain-guard/db-password` | Password from the drain-guard Secret |
| `--db-sslmode`, `--db-sslrootcert` | `verify-full`, `/opt/certs/ca.crt` | Use `--db-sslmode=disable` when client-to-node TLS is off |
| `--db-auth` | `password` | How drain-guard logs in to the lock database: `password` (`--db-password-file`) or `cert` (`--db-sslcert`; needs `--db-sslmode` `verify-full` or `verify-ca`) over `--db-hosts`, or `local`, the password over `--db-local-socket`. See [migrations/](migrations/README.md#how-drain-guard-logs-in) for the hba rule each needs |
| `--db-sslcert`, `--db-sslkey` | `/opt/drain-guard/db-client/tls.crt`, `/opt/drain-guard/db-client/tls.key` | Client certificate for `--db-auth=cert`, CN `drain_guard`; reloaded when the files change |
| `--tls-cert`, `--tls-key` | `/opt/certs/tls.crt`, `/opt/certs/tls.key` | Webhook certificate; reloaded when the files change |
| `--lock-ttl` | `45s` | Lifetime of a lock that has not passed, and how long a pass answers retries of the same eviction before they are checked again |
| `--validation-wait` | `20s` | Must be below `--request-deadline` |
| `--request-deadline` | `25s` | Must be below the API server's 30s webhook cap |
| `--check-timeout` | `40s` | Must be below `--lock-ttl`. On SIGTERM, drain-guard waits up to this plus 5s for running checks to record their results, so set the drain-guard pods' `terminationGracePeriodSeconds` above that (45s by default) |
| `--uptime-report-lag` | `6s` | How much more than its heartbeat age a tserver's reported uptime can be behind the real one: the uptime is sent only with the metrics heartbeat (`tserver_heartbeat_metrics_interval_ms`, 5s) and truncated to whole seconds, so set it to that interval plus 1s. Used only before 2026.2, whose tserver listing has no `start_time_us`: a tserver counts as restarted only if its uptime plus its heartbeat age plus this is below the time since its eviction was allowed. A restart faster than this after the allow is not seen and waits for `--eviction-settle-timeout`; a value below the metrics interval plus 1s could release the lock while the old tserver is still up. At least `6s`, and below `--eviction-settle-timeout` |
| `--eviction-settle-timeout` | `7m` | Longest a passed eviction keeps the lock while its server goes down. Cover the pods' termination grace period (300s in the yugabyte chart) plus `tserver_unresponsive_timeout_ms`. Not below `--lock-ttl` |
| `--follower-lag-bound` | `1000ms` | Passed to `are_nodes_safe_to_take_down`, as a duration such as `500ms` or `2s` |
| `--heartbeat-timeout` | `15s` | Oldest a tserver's last heartbeat can be for it to count as available. Tservers heartbeat every second; the master marks one DEAD only after `tserver_unresponsive_timeout_ms` (60s) |
| `--tserver-min-available`, `--master-min-available` | `1`, `1` | Servers of that type, other than the one taken down, that must stay available (see step 4). Like a PodDisruptionBudget's integer `minAvailable`, the number is fixed: a server that is missing or being recreated does not lower it, and stale DEAD registrations do not count. Counted across the whole universe, every zone and Kubernetes cluster (read replicas included for tservers), so set it from the universe's total, e.g. 3 of 5 tservers for at most two down. `0` skips the check |

## Build

```
make             # format, vet, test and build build/drain-guard for this platform
make build-all   # build/drain-guard-<os>-<arch> for each of PLATFORMS
```

These binaries run in FIPS mode, where TLS rejects certificates with an RSA key below 2048 bits or
a SHA-1 signature. `GODEBUG=fips140=off` in the environment turns it off.

`docker/build-image.sh --repository <repository> --tag <tag>` builds the container image for one
architecture, this machine's unless `--arch` is given. It needs docker and a login to quay.io for
the base image. The image only carries the binary: the `yb-drain-guard` chart's init container
copies `/opt/drain-guard/bin/drain-guard` out of it, and drain-guard runs in the universe's own
image, whose yb-admin matches the universe's version.

drain-guard needs a yb-admin with `are_nodes_safe_to_take_down` (2024.2.8.0+, 2025.1.4.0+ or
2025.2+), matching the universe's version.
