// Copyright (c) Yugabyte, Inc.

package com.yugabyte.yw.common.operator.utils;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.backuprestore.ybc.YbcManager;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.kms.util.KeyProvider;
import com.yugabyte.yw.forms.EncryptionAtRestConfig;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.KmsConfig;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import io.yugabyte.operator.v1alpha1.YBUniverseSpec;
import io.yugabyte.operator.v1alpha1.ybuniversespec.GFlags;
import io.yugabyte.operator.v1alpha1.ybuniversespec.KubernetesOverrides;
import io.yugabyte.operator.v1alpha1.ybuniversespec.gflags.PerAZ;
import java.util.HashMap;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class UniverseImporterTest extends FakeDBApplication {

  @Mock private YbcManager mockYbcManager;

  private UniverseImporter universeImporter;
  private Customer testCustomer;
  private Universe testUniverse;
  private YBUniverseSpec testSpec;

  @Before
  public void setUp() {
    universeImporter = new UniverseImporter(mockYbcManager);
    testCustomer = ModelFactory.testCustomer();
    testUniverse = ModelFactory.createUniverse("test-universe", testCustomer.getId());
    testSpec = new YBUniverseSpec();
  }

  @Test
  public void testSetKubernetesOverridesSpecFromUniverse_NullOverrides() {
    // Setup: Set universeOverrides to null
    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.getPrimaryCluster().userIntent.universeOverrides = null;
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(testUniverse.getUniverseUUID(), updater);
    testUniverse = Universe.getOrBadRequest(testUniverse.getUniverseUUID());

    // Execute
    universeImporter.setKubernetesOverridesSpecFromUniverse(testSpec, testUniverse);

    // Verify: No KubernetesOverrides should be set
    assertNull(testSpec.getKubernetesOverrides());
  }

  @Test
  public void testSetKubernetesOverridesSpecFromUniverse_EmptyOverrides() {
    // Setup: Set universeOverrides to empty string
    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.getPrimaryCluster().userIntent.universeOverrides = "";
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(testUniverse.getUniverseUUID(), updater);
    testUniverse = Universe.getOrBadRequest(testUniverse.getUniverseUUID());

    // Execute
    universeImporter.setKubernetesOverridesSpecFromUniverse(testSpec, testUniverse);

    // Verify: No KubernetesOverrides should be set
    assertNull(testSpec.getKubernetesOverrides());
  }

  @Test
  public void testSetKubernetesOverridesSpecFromUniverse_ValidYaml() {
    // Setup: Set valid YAML overrides
    String validYaml =
        "nodeSelector:\n"
            + "  kubernetes.io/os: linux\n"
            + "resource:\n"
            + "  master:\n"
            + "    limits:\n"
            + "      cpu: '2'\n"
            + "      memory: 4Gi\n"
            + "  tserver:\n"
            + "    limits:\n"
            + "      cpu: '4'\n"
            + "      memory: 8Gi\n";

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.getPrimaryCluster().userIntent.universeOverrides = validYaml;
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(testUniverse.getUniverseUUID(), updater);
    testUniverse = Universe.getOrBadRequest(testUniverse.getUniverseUUID());

    // Execute
    universeImporter.setKubernetesOverridesSpecFromUniverse(testSpec, testUniverse);

    // Verify: KubernetesOverrides should be set correctly
    KubernetesOverrides overrides = testSpec.getKubernetesOverrides();
    assertNotNull(overrides);
    assertNotNull(overrides.getNodeSelector());
    assertEquals("linux", overrides.getNodeSelector().get("kubernetes.io/os"));
    assertNotNull(overrides.getResource());
    assertNotNull(overrides.getResource().getMaster());
    assertNotNull(overrides.getResource().getMaster().getLimits());
    assertEquals("2", overrides.getResource().getMaster().getLimits().getCpu().getStrVal());
    assertEquals("4Gi", overrides.getResource().getMaster().getLimits().getMemory().getStrVal());
    assertNotNull(overrides.getResource().getTserver());
    assertNotNull(overrides.getResource().getTserver().getLimits());
    assertEquals("4", overrides.getResource().getTserver().getLimits().getCpu().getStrVal());
    assertEquals("8Gi", overrides.getResource().getTserver().getLimits().getMemory().getStrVal());
  }

  @Test
  public void testSetKubernetesOverridesSpecFromUniverse_ValidYamlWithAdditionalProperties() {
    // Setup: Set valid YAML overrides with additional properties
    String validYaml =
        "nodeSelector:\n"
            + "  kubernetes.io/os: linux\n"
            + "customProperty:\n"
            + "  key: value\n"
            + "anotherProperty: test\n";

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.getPrimaryCluster().userIntent.universeOverrides = validYaml;
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(testUniverse.getUniverseUUID(), updater);
    testUniverse = Universe.getOrBadRequest(testUniverse.getUniverseUUID());

    // Execute
    universeImporter.setKubernetesOverridesSpecFromUniverse(testSpec, testUniverse);

    // Verify: KubernetesOverrides should be set correctly with additional properties
    KubernetesOverrides overrides = testSpec.getKubernetesOverrides();
    assertNotNull(overrides);
    assertNotNull(overrides.getNodeSelector());
    assertEquals("linux", overrides.getNodeSelector().get("kubernetes.io/os"));
    assertNotNull(overrides.getAdditionalProperties());
    assertTrue(overrides.getAdditionalProperties().containsKey("customProperty"));
    assertTrue(overrides.getAdditionalProperties().containsKey("anotherProperty"));
  }

  @Test
  public void testSetKubernetesOverridesSpecFromUniverse_InvalidYaml() {
    // Setup: Set invalid YAML overrides
    String invalidYaml = "invalid: yaml: content: [";

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.getPrimaryCluster().userIntent.universeOverrides = invalidYaml;
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(testUniverse.getUniverseUUID(), updater);
    testUniverse = Universe.getOrBadRequest(testUniverse.getUniverseUUID());

    // Execute and Verify: Should throw RuntimeException
    RuntimeException exception =
        assertThrows(
            RuntimeException.class,
            () -> universeImporter.setKubernetesOverridesSpecFromUniverse(testSpec, testUniverse));

    assertEquals("Error in setting KubernetesOverridesSpecFromUniverse", exception.getMessage());
    assertNotNull(exception.getCause());
  }

  @Test
  public void testSetKubernetesOverridesSpecFromUniverse_JsonProcessingException() {
    // Setup: Use malformed YAML that will cause parsing issues                     bad indent here.
    String malformedYaml =
        "nodeSelector:\n"
            + "  kubernetes.io/os: linux\n"
            + "service:\n"
            + "  type: ClusterIP\n"
            + "resource:\n"
            + "  master:\n"
            + "  limits:\n"
            + "    cpu: 'invalid_cpu_value'\n"
            + "    memory: 'invalid_memory_value'\n";

    Universe.UniverseUpdater malformedUpdater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.getPrimaryCluster().userIntent.universeOverrides = malformedYaml;
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(testUniverse.getUniverseUUID(), malformedUpdater);
    testUniverse = Universe.getOrBadRequest(testUniverse.getUniverseUUID());

    // Execute and Verify: Should throw RuntimeException
    RuntimeException exception =
        assertThrows(
            RuntimeException.class,
            () -> universeImporter.setKubernetesOverridesSpecFromUniverse(testSpec, testUniverse));

    assertEquals("Error in setting KubernetesOverridesSpecFromUniverse", exception.getMessage());
    assertNotNull(exception.getCause());
  }

  @Test
  public void testSetKubernetesOverridesSpecFromUniverse_ComplexYaml() {
    // Setup: Set complex YAML overrides with multiple sections
    String complexYaml =
        "nodeSelector:\n"
            + "  kubernetes.io/os: linux\n"
            + "  node-role.kubernetes.io/worker: \"\"\n"
            + "resource:\n"
            + "  master:\n"
            + "    limits:\n"
            + "      cpu: '2'\n"
            + "      memory: 4Gi\n"
            + "    requests:\n"
            + "      cpu: '1'\n"
            + "      memory: 2Gi\n"
            + "  tserver:\n"
            + "    limits:\n"
            + "      cpu: '4'\n"
            + "      memory: 8Gi\n"
            + "    requests:\n"
            + "      cpu: '2'\n"
            + "      memory: 4Gi\n"
            + "master:\n"
            + "  extraEnv:\n"
            + "    - name: TEST_ENV\n"
            + "      value: test_value\n"
            + "tserver:\n"
            + "  extraEnv:\n"
            + "    - name: TEST_ENV\n"
            + "      value: test_value\n";

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.getPrimaryCluster().userIntent.universeOverrides = complexYaml;
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(testUniverse.getUniverseUUID(), updater);
    testUniverse = Universe.getOrBadRequest(testUniverse.getUniverseUUID());

    // Execute
    universeImporter.setKubernetesOverridesSpecFromUniverse(testSpec, testUniverse);

    // Verify: KubernetesOverrides should be set correctly with all sections
    KubernetesOverrides overrides = testSpec.getKubernetesOverrides();
    assertNotNull(overrides);

    // Verify nodeSelector
    assertNotNull(overrides.getNodeSelector());
    assertEquals("linux", overrides.getNodeSelector().get("kubernetes.io/os"));
    assertEquals("", overrides.getNodeSelector().get("node-role.kubernetes.io/worker"));

    // Verify resource limits and requests
    assertNotNull(overrides.getResource());
    assertNotNull(overrides.getResource().getMaster());
    assertNotNull(overrides.getResource().getMaster().getLimits());
    assertEquals("2", overrides.getResource().getMaster().getLimits().getCpu().getStrVal());
    assertEquals("4Gi", overrides.getResource().getMaster().getLimits().getMemory().getStrVal());
    assertNotNull(overrides.getResource().getMaster().getRequests());
    assertEquals("1", overrides.getResource().getMaster().getRequests().getCpu().getStrVal());
    assertEquals("2Gi", overrides.getResource().getMaster().getRequests().getMemory().getStrVal());

    assertNotNull(overrides.getResource().getTserver());
    assertNotNull(overrides.getResource().getTserver().getLimits());
    assertEquals("4", overrides.getResource().getTserver().getLimits().getCpu().getStrVal());
    assertEquals("8Gi", overrides.getResource().getTserver().getLimits().getMemory().getStrVal());
    assertNotNull(overrides.getResource().getTserver().getRequests());
    assertEquals("2", overrides.getResource().getTserver().getRequests().getCpu().getStrVal());
    assertEquals("4Gi", overrides.getResource().getTserver().getRequests().getMemory().getStrVal());

    // Verify master and tserver sections
    assertNotNull(overrides.getMaster());
    assertNotNull(overrides.getTserver());
  }

  @Test
  public void testSetKubernetesOverridesSpecFromUniverse_MinimalYaml() {
    // Setup: Set minimal YAML overrides
    String minimalYaml = "nodeSelector:\n  kubernetes.io/os: linux\n";

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.getPrimaryCluster().userIntent.universeOverrides = minimalYaml;
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(testUniverse.getUniverseUUID(), updater);
    testUniverse = Universe.getOrBadRequest(testUniverse.getUniverseUUID());

    // Execute
    universeImporter.setKubernetesOverridesSpecFromUniverse(testSpec, testUniverse);

    // Verify: KubernetesOverrides should be set correctly with minimal data
    KubernetesOverrides overrides = testSpec.getKubernetesOverrides();
    assertNotNull(overrides);
    assertNotNull(overrides.getNodeSelector());
    assertEquals("linux", overrides.getNodeSelector().get("kubernetes.io/os"));
    // Other fields should be null for minimal YAML
    assertNull(overrides.getResource());
    assertNull(overrides.getMaster());
    assertNull(overrides.getTserver());
  }

  /**
   * The universe CR points at the KMSConfig CR by name, and the operator resolves that name back to
   * the config UUID. Getting the name wrong leaves encryption at rest permanently unresolvable, so
   * it has to be derived the same way the imported KMSConfig CR is named.
   */
  @Test
  public void testSetEncryptionAtRestSpecFromUniverse() {
    // A universe that never had encryption at rest leaves the block off entirely.
    universeImporter.setEncryptionAtRestSpecFromUniverse(testSpec, testUniverse);
    assertNull(testSpec.getEncryptionAtRest());

    KmsConfig kmsConfig =
        KmsConfig.createKMSConfig(
            testCustomer.getUuid(), KeyProvider.AWS, Json.newObject(), "My KMS Config");
    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.encryptionAtRestConfig = new EncryptionAtRestConfig();
          universeDetails.encryptionAtRestConfig.encryptionAtRestEnabled = true;
          universeDetails.encryptionAtRestConfig.kmsConfigUUID = kmsConfig.getConfigUUID();
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(testUniverse.getUniverseUUID(), updater);
    testUniverse = Universe.getOrBadRequest(testUniverse.getUniverseUUID());

    universeImporter.setEncryptionAtRestSpecFromUniverse(testSpec, testUniverse);

    assertNotNull(testSpec.getEncryptionAtRest());
    assertEquals("my-kms-config", testSpec.getEncryptionAtRest().getKmsConfig());
    assertTrue(testSpec.getEncryptionAtRest().getEnabled());
  }

  private AvailabilityZone createK8sAz() {
    Provider provider = ModelFactory.kubernetesProvider(testCustomer);
    Region region = Region.create(provider, "region-1", "Region 1", "default-image");
    return AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
  }

  // Moves the universe onto nodeAz's provider with its nodes in nodeAz, and sets per-AZ gflags for
  // flagsAzUuid.
  private void setPerAZGFlags(AvailabilityZone nodeAz, UUID flagsAzUuid) {
    SpecificGFlags gflags =
        SpecificGFlags.construct(
            new HashMap<>(), new HashMap<>(Map.of("ysql_enable_packed_row", "true")));
    SpecificGFlags.PerProcessFlags azFlags = new SpecificGFlags.PerProcessFlags();
    azFlags.value.put(
        ServerType.TSERVER, new HashMap<>(Map.of("log_min_seconds_to_retain", "1000")));
    azFlags.value.put(ServerType.MASTER, new HashMap<>(Map.of("v", "2")));
    gflags.getPerAZ().put(flagsAzUuid, azFlags);
    ModelFactory.addNodesToUniverse(testUniverse.getUniverseUUID(), 2);
    Universe.saveDetails(
        testUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.getPrimaryCluster().userIntent.provider =
              nodeAz.getProvider().getUuid().toString();
          details.nodeDetailsSet.forEach(n -> n.azUuid = nodeAz.getUuid());
          details.getPrimaryCluster().userIntent.specificGFlags = gflags;
          u.setUniverseDetails(details);
        });
    testUniverse = Universe.getOrBadRequest(testUniverse.getUniverseUUID());
  }

  @Test
  public void testSetGflagsSpecFromUniverse_PerAZKeyedByAzCode() {
    AvailabilityZone az = createK8sAz();
    setPerAZGFlags(az, az.getUuid());

    universeImporter.setGflagsSpecFromUniverse(testSpec, testUniverse);

    GFlags gflags = testSpec.getGFlags();
    assertEquals(Map.of("ysql_enable_packed_row", "true"), gflags.getTserverGFlags());
    assertEquals(Set.of("az-1"), gflags.getPerAZ().keySet());
    PerAZ perAZ = gflags.getPerAZ().get("az-1");
    assertEquals(Map.of("log_min_seconds_to_retain", "1000"), perAZ.getTserverGFlags());
    assertEquals(Map.of("v", "2"), perAZ.getMasterGFlags());
  }

  @Test
  public void testSetGflagsSpecFromUniverse_PerAZForAzWithoutNodesSkipped() {
    // An entry for an AZ that has since been deleted applies to no node.
    setPerAZGFlags(createK8sAz(), UUID.randomUUID());

    universeImporter.setGflagsSpecFromUniverse(testSpec, testUniverse);

    assertTrue(testSpec.getGFlags().getPerAZ().isEmpty());
  }

  @Test
  public void testSetGflagsSpecFromUniverse_PerAZForInactiveAzFails() {
    AvailabilityZone az = createK8sAz();
    setPerAZGFlags(az, az.getUuid());
    // The operator resolves AZ codes among active AZs only.
    az.setActive(false);
    az.update();

    assertThrows(
        PlatformServiceException.class,
        () -> universeImporter.setGflagsSpecFromUniverse(testSpec, testUniverse));
  }
}
