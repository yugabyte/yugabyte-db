// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.inOrder;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.when;

import com.google.common.collect.ImmutableList;
import io.fabric8.kubernetes.api.model.apps.StatefulSet;
import io.fabric8.kubernetes.api.model.apps.StatefulSetBuilder;
import io.fabric8.kubernetes.api.model.apps.StatefulSetList;
import io.fabric8.kubernetes.client.KubernetesClient;
import io.fabric8.kubernetes.client.dsl.AppsAPIGroupDSL;
import io.fabric8.kubernetes.client.dsl.FilterWatchListDeletable;
import io.fabric8.kubernetes.client.dsl.MixedOperation;
import io.fabric8.kubernetes.client.dsl.NonNamespaceOperation;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Test;
import org.mockito.InOrder;

public class NativeKubernetesManagerTest {

  @Test
  @SuppressWarnings({"rawtypes", "unchecked"})
  public void testDeleteStorageDeletesStatefulSetsThenPVCs() {
    NativeKubernetesManager kubernetesManager = spy(new NativeKubernetesManager());
    KubernetesClient client = mock(KubernetesClient.class);
    doReturn(client).when(kubernetesManager).getClient(any());

    AppsAPIGroupDSL apps = mock(AppsAPIGroupDSL.class);
    MixedOperation statefulSetOperation = mock(MixedOperation.class);
    NonNamespaceOperation statefulSetsInNamespace = mock(NonNamespaceOperation.class);
    FilterWatchListDeletable statefulSets = mock(FilterWatchListDeletable.class);
    when(client.apps()).thenReturn(apps);
    when(apps.statefulSets()).thenReturn(statefulSetOperation);
    when(statefulSetOperation.inNamespace("demo-namespace")).thenReturn(statefulSetsInNamespace);
    when(statefulSetsInNamespace.withLabelIn("release", "demo-az1", "demo-az2"))
        .thenReturn(statefulSets);

    MixedOperation pvcOperation = mock(MixedOperation.class);
    NonNamespaceOperation pvcsInNamespace = mock(NonNamespaceOperation.class);
    FilterWatchListDeletable pvcs = mock(FilterWatchListDeletable.class);
    when(client.persistentVolumeClaims()).thenReturn(pvcOperation);
    when(pvcOperation.inNamespace("demo-namespace")).thenReturn(pvcsInNamespace);
    when(pvcsInNamespace.withLabelIn("release", "demo-az1", "demo-az2")).thenReturn(pvcs);

    kubernetesManager.deleteStorage(
        UUID.randomUUID(),
        Map.of("KUBECONFIG", "test"),
        ImmutableList.of("demo-az1", "demo-az2"),
        "demo-namespace");

    InOrder inOrder = inOrder(statefulSets, pvcs);
    inOrder.verify(statefulSets).delete();
    inOrder.verify(pvcs).delete();
  }

  // Reads one StatefulSet by label selector and applies the same ready rule as the kubectl path.
  @SuppressWarnings({"rawtypes", "unchecked"})
  private NativeKubernetesManager managerWithStatefulSets(List<StatefulSet> items) {
    NativeKubernetesManager kubernetesManager = spy(new NativeKubernetesManager());
    KubernetesClient client = mock(KubernetesClient.class);
    doReturn(client).when(kubernetesManager).getClient(any());
    AppsAPIGroupDSL apps = mock(AppsAPIGroupDSL.class);
    MixedOperation statefulSetOperation = mock(MixedOperation.class);
    NonNamespaceOperation statefulSetsInNamespace = mock(NonNamespaceOperation.class);
    FilterWatchListDeletable statefulSets = mock(FilterWatchListDeletable.class);
    when(client.apps()).thenReturn(apps);
    when(apps.statefulSets()).thenReturn(statefulSetOperation);
    when(statefulSetOperation.inNamespace("demo-namespace")).thenReturn(statefulSetsInNamespace);
    when(statefulSetsInNamespace.withLabelSelector("app=yb-tserver,release=demo"))
        .thenReturn(statefulSets);
    StatefulSetList list = new StatefulSetList();
    list.setItems(items);
    when(statefulSets.list()).thenReturn(list);
    return kubernetesManager;
  }

  private static StatefulSet statefulSet(Integer replicas, Integer readyReplicas) {
    return new StatefulSetBuilder()
        .withNewStatus()
        .withReplicas(replicas)
        .withReadyReplicas(readyReplicas)
        .endStatus()
        .build();
  }

  @Test
  public void testCheckStatefulSetStatus() {
    Map<String, String> config = Map.of("KUBECONFIG", "test");
    String selector = "app=yb-tserver,release=demo";
    assertTrue(
        managerWithStatefulSets(List.of(statefulSet(3, 3)))
            .checkStatefulSetStatus(config, "demo-namespace", selector, 3));
    assertFalse(
        managerWithStatefulSets(List.of(statefulSet(3, 2)))
            .checkStatefulSetStatus(config, "demo-namespace", selector, 3));
    // Kubernetes omits readyReplicas while it is 0.
    assertFalse(
        managerWithStatefulSets(List.of(statefulSet(3, null)))
            .checkStatefulSetStatus(config, "demo-namespace", selector, 3));
    assertThrows(
        RuntimeException.class,
        () ->
            managerWithStatefulSets(List.of())
                .checkStatefulSetStatus(config, "demo-namespace", selector, 3));
  }
}
