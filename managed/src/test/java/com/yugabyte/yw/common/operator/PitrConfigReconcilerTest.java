// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.operator;

import static org.junit.Assert.assertEquals;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.ValidatingFormFactory;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.operator.utils.KubernetesClientFactory;
import com.yugabyte.yw.common.operator.utils.OperatorUtils;
import com.yugabyte.yw.common.operator.utils.OperatorWorkQueue;
import com.yugabyte.yw.common.operator.utils.ResourceAnnotationKeys;
import com.yugabyte.yw.common.operator.utils.UniverseImporter;
import com.yugabyte.yw.common.pitr.PitrConfigHelper;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.forms.CreatePitrConfigParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import io.fabric8.kubernetes.api.model.KubernetesResourceList;
import io.fabric8.kubernetes.api.model.ObjectMeta;
import io.fabric8.kubernetes.api.model.OwnerReference;
import io.fabric8.kubernetes.client.KubernetesClient;
import io.fabric8.kubernetes.client.dsl.MixedOperation;
import io.fabric8.kubernetes.client.dsl.NonNamespaceOperation;
import io.fabric8.kubernetes.client.dsl.Resource;
import io.fabric8.kubernetes.client.informers.SharedIndexInformer;
import io.yugabyte.operator.v1alpha1.PitrConfig;
import io.yugabyte.operator.v1alpha1.PitrConfigSpec;
import io.yugabyte.operator.v1alpha1.PitrConfigStatus;
import java.util.Collections;
import java.util.Map;
import java.util.UUID;
import java.util.function.UnaryOperator;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.Mockito;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.CommonTypes;

@RunWith(MockitoJUnitRunner.class)
public class PitrConfigReconcilerTest extends FakeDBApplication {

  private PitrConfigHelper mockPitrConfigHelper;
  private ValidatingFormFactory mockFormFactory;
  private OperatorUtils mockOperatorUtils;
  private KubernetesClient mockClient;
  private YBInformerFactory mockInformerFactory;
  private MixedOperation<PitrConfig, KubernetesResourceList<PitrConfig>, Resource<PitrConfig>>
      mockResourceClient;
  private NonNamespaceOperation<
          PitrConfig, KubernetesResourceList<PitrConfig>, Resource<PitrConfig>>
      mockInNamespaceResourceClient;
  private Resource<PitrConfig> mockPitrConfigResource;
  private Customer testCustomer;
  private Universe testUniverse;
  private PitrConfigReconciler pitrConfigReconciler;
  private final String namespace = "test-namespace";

  @Before
  @SuppressWarnings("unchecked")
  public void setup() {
    mockPitrConfigHelper = Mockito.mock(PitrConfigHelper.class);
    mockFormFactory = Mockito.mock(ValidatingFormFactory.class);
    mockClient = Mockito.mock(KubernetesClient.class);

    mockOperatorUtils =
        spy(
            new OperatorUtils(
                Mockito.mock(RuntimeConfGetter.class),
                mockReleaseManager,
                mockYbcManager,
                mockFormFactory,
                Mockito.mock(YBClientService.class),
                Mockito.mock(KubernetesClientFactory.class),
                Mockito.mock(UniverseImporter.class),
                Mockito.mock(KubernetesManagerFactory.class)));

    mockInformerFactory = Mockito.mock(YBInformerFactory.class);
    mockResourceClient = Mockito.mock(MixedOperation.class);
    mockInNamespaceResourceClient = Mockito.mock(NonNamespaceOperation.class);
    mockPitrConfigResource = Mockito.mock(Resource.class);

    // Using lenient() for shared setup mocks to avoid UnnecessaryStubbingException
    lenient()
        .when(mockInformerFactory.getSharedIndexInformer(eq(PitrConfig.class), any()))
        .thenReturn(Mockito.mock(SharedIndexInformer.class));

    lenient().when(mockClient.resources(eq(PitrConfig.class))).thenReturn(mockResourceClient);
    lenient()
        .when(mockResourceClient.inNamespace(anyString()))
        .thenReturn(mockInNamespaceResourceClient);
    lenient()
        .when(mockInNamespaceResourceClient.withName(anyString()))
        .thenReturn(mockPitrConfigResource);
    lenient()
        .when(mockInNamespaceResourceClient.resource(any(PitrConfig.class)))
        .thenReturn(mockPitrConfigResource);

    try {
      // Stubbing the owner reference call as lenient because the LockedUniverse test skips this
      // path
      lenient()
          .doReturn(new OwnerReference())
          .when(mockOperatorUtils)
          .getResourceOwnerReference(any(), any());
    } catch (Exception e) {
    }

    pitrConfigReconciler =
        spy(
            new PitrConfigReconciler(
                mockPitrConfigHelper,
                mockFormFactory,
                namespace,
                mockOperatorUtils,
                mockClient,
                mockInformerFactory));

    testCustomer = ModelFactory.testCustomer();
    testUniverse = ModelFactory.createUniverse("test-universe", testCustomer.getId());
  }

  private PitrConfig createPitrConfigCr(String name) {
    PitrConfig pitrConfig = new PitrConfig();
    ObjectMeta metadata = new ObjectMeta();
    metadata.setName(name);
    metadata.setNamespace(namespace);
    metadata.setUid(UUID.randomUUID().toString());
    pitrConfig.setMetadata(metadata);
    PitrConfigSpec spec = new PitrConfigSpec();
    spec.setUniverse("test-universe");
    spec.setTableType(PitrConfigSpec.TableType.YSQL);
    pitrConfig.setSpec(spec);
    return pitrConfig;
  }

  @Test
  public void testCreateNewPitrConfig() throws Exception {
    PitrConfig pitrConfig = createPitrConfigCr("test-pitr");
    UUID taskUUID = UUID.randomUUID();

    doReturn(new CreatePitrConfigParams())
        .when(mockOperatorUtils)
        .getCreatePitrConfigParamsFromCr(any());
    doReturn(testUniverse)
        .when(mockOperatorUtils)
        .getUniverseFromNameAndNamespace(eq(testCustomer.getId()), anyString(), anyString());

    when(mockPitrConfigHelper.createPitrConfig(any(), any(), any(), any(), any()))
        .thenReturn(taskUUID);

    pitrConfigReconciler.createActionReconcile(pitrConfig, testCustomer);

    verify(mockPitrConfigHelper, times(1)).createPitrConfig(any(), any(), any(), any(), any());
    assertEquals(
        taskUUID,
        pitrConfigReconciler.getPitrConfigTaskMapValue(
            OperatorWorkQueue.getWorkQueueKey(pitrConfig.getMetadata())));
  }

  @Test
  public void testCreateSetsFinalizer() throws Exception {
    PitrConfig pitrConfig = createPitrConfigCr("test-pitr");
    pitrConfig.getMetadata().setFinalizers(Collections.emptyList());

    doReturn(new CreatePitrConfigParams())
        .when(mockOperatorUtils)
        .getCreatePitrConfigParamsFromCr(any());
    doReturn(testUniverse)
        .when(mockOperatorUtils)
        .getUniverseFromNameAndNamespace(eq(testCustomer.getId()), anyString(), anyString());

    pitrConfigReconciler.createActionReconcile(pitrConfig, testCustomer);

    verify(mockPitrConfigResource, times(1)).patch(any(PitrConfig.class));
    assertEquals(OperatorUtils.YB_FINALIZER, pitrConfig.getMetadata().getFinalizers().get(0));
  }

  @Test
  public void testCreateRequeuesWhenUniverseLocked() throws Exception {
    PitrConfig pitrConfig = createPitrConfigCr("test-pitr");

    Universe lockedUniverse = ModelFactory.createUniverse("locked-universe", testCustomer.getId());
    Universe.saveDetails(
        lockedUniverse.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().updateInProgress = true;
        });
    lockedUniverse = Universe.getOrBadRequest(lockedUniverse.getUniverseUUID());

    doReturn(new CreatePitrConfigParams())
        .when(mockOperatorUtils)
        .getCreatePitrConfigParamsFromCr(any());
    doReturn(lockedUniverse)
        .when(mockOperatorUtils)
        .getUniverseFromNameAndNamespace(eq(testCustomer.getId()), anyString(), anyString());

    pitrConfigReconciler.createActionReconcile(pitrConfig, testCustomer);

    verify(mockPitrConfigHelper, never()).createPitrConfig(any(), any(), any(), any(), any());
  }

  /**
   * Creates a resource for database db1 whose status names a PITR config that does not exist
   * anymore, as it is after a DR config has deleted that PITR config to recreate it.
   */
  private PitrConfig createPitrConfigCrNamingDeletedPitrConfig() throws Exception {
    PitrConfig pitrConfig = createPitrConfigCr("test-pitr");
    pitrConfig.getSpec().setDatabase("db1");
    PitrConfigStatus status = new PitrConfigStatus();
    status.setResourceUUID(UUID.randomUUID().toString());
    pitrConfig.setStatus(status);

    doReturn(new CreatePitrConfigParams())
        .when(mockOperatorUtils)
        .getCreatePitrConfigParamsFromCr(any());
    doReturn(testUniverse)
        .when(mockOperatorUtils)
        .getUniverseFromNameAndNamespace(eq(testCustomer.getId()), anyString(), anyString());
    return pitrConfig;
  }

  private com.yugabyte.yw.models.PitrConfig createPitrConfigModel(boolean createdForDr) {
    CreatePitrConfigParams params = new CreatePitrConfigParams();
    params.setUniverseUUID(testUniverse.getUniverseUUID());
    params.customerUUID = testCustomer.getUuid();
    params.name = "test-pitr";
    params.keyspaceName = "db1";
    params.tableType = CommonTypes.TableType.PGSQL_TABLE_TYPE;
    params.retentionPeriodInSeconds = 7200L;
    params.intervalInSeconds = 1200L;
    params.createdForDr = createdForDr;
    return com.yugabyte.yw.models.PitrConfig.create(UUID.randomUUID(), params);
  }

  // The PITR config that a DR config creates in place of the one that the resource manages has
  // another UUID. The resource must follow it instead of failing on the one that is gone.
  @Test
  @SuppressWarnings("unchecked")
  public void testCreateFollowsPitrConfigThatReplacedTheOneInStatus() throws Exception {
    PitrConfig pitrConfig = createPitrConfigCrNamingDeletedPitrConfig();
    com.yugabyte.yw.models.PitrConfig replacement = createPitrConfigModel(false /* createdForDr */);

    pitrConfigReconciler.createActionReconcile(pitrConfig, testCustomer);

    assertEquals(replacement.getUuid().toString(), pitrConfig.getStatus().getResourceUUID());
    verify(mockPitrConfigHelper, never()).createPitrConfig(any(), any(), any(), any(), any());

    // What is written to the resource on the server.
    PitrConfig latest = createPitrConfigCr("test-pitr");
    latest.setStatus(new PitrConfigStatus());
    latest.getMetadata().setAnnotations(Map.of(ResourceAnnotationKeys.YBA_RESOURCE_ID, "old"));
    ArgumentCaptor<UnaryOperator<PitrConfig>> statusEdit =
        ArgumentCaptor.forClass(UnaryOperator.class);
    verify(mockPitrConfigResource).editStatus(statusEdit.capture());
    assertEquals(
        replacement.getUuid().toString(),
        statusEdit.getValue().apply(latest).getStatus().getResourceUUID());
    ArgumentCaptor<UnaryOperator<PitrConfig>> metadataEdit =
        ArgumentCaptor.forClass(UnaryOperator.class);
    verify(mockPitrConfigResource).edit(metadataEdit.capture());
    assertEquals(
        replacement.getUuid(),
        OperatorUtils.getYbaResourceId(metadataEdit.getValue().apply(latest).getMetadata()));
  }

  // A PITR config that DR created for the database is not the one of the user, so the resource
  // must not take it over.
  @Test
  public void testCreateDoesNotFollowPitrConfigCreatedForDr() throws Exception {
    PitrConfig pitrConfig = createPitrConfigCrNamingDeletedPitrConfig();
    String resourceUuid = pitrConfig.getStatus().getResourceUUID();
    createPitrConfigModel(true /* createdForDr */);

    pitrConfigReconciler.createActionReconcile(pitrConfig, testCustomer);

    assertEquals(resourceUuid, pitrConfig.getStatus().getResourceUUID());
    verify(mockPitrConfigResource, never()).editStatus(any());
  }

  // When nothing has replaced the PITR config that the status names, e.g., the DR task failed
  // before recreating it, the PITR config is created again as the resource describes it.
  @Test
  public void testCreateWhenPitrConfigInStatusIsGone() throws Exception {
    PitrConfig pitrConfig = createPitrConfigCrNamingDeletedPitrConfig();
    UUID taskUUID = UUID.randomUUID();
    when(mockPitrConfigHelper.createPitrConfig(any(), any(), any(), any(), any()))
        .thenReturn(taskUUID);

    pitrConfigReconciler.createActionReconcile(pitrConfig, testCustomer);

    verify(mockPitrConfigHelper, times(1)).createPitrConfig(any(), any(), any(), any(), any());
    verify(mockPitrConfigResource, never()).editStatus(any());
  }
}
