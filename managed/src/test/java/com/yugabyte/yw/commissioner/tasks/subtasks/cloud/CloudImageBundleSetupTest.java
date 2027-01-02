// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks.cloud;

import static org.junit.Assert.assertEquals;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.ImageBundleDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import java.util.List;
import java.util.Optional;
import org.junit.Before;
import org.junit.Test;

public class CloudImageBundleSetupTest extends FakeDBApplication {

  private Provider provider;

  @Before
  public void setUp() {
    Customer customer = ModelFactory.testCustomer();
    provider = ModelFactory.gcpProvider(customer);
    Region.create(provider, "us-west1", "us-west1", null);
  }

  private String createBundle(String sshUser) {
    ImageBundleDetails details = new ImageBundleDetails();
    details.setArch(Architecture.x86_64);
    details.setGlobalYbImage("projects/project/global/images/image");
    details.setSshUser(sshUser);
    ImageBundle bundle = new ImageBundle();
    bundle.setName("custom");
    bundle.setDetails(details);
    bundle.setUseAsDefault(true);

    CloudImageBundleSetup.Params params = new CloudImageBundleSetup.Params();
    params.providerUUID = provider.getUuid();
    params.imageBundles = List.of(bundle);
    CloudImageBundleSetup task = AbstractTaskBase.createTask(CloudImageBundleSetup.class);
    task.initialize(params);
    task.run();

    List<ImageBundle> bundles = ImageBundle.getAll(provider.getUuid());
    assertEquals(1, bundles.size());
    return bundles.get(0).getDetails().getSshUser();
  }

  @Test
  public void testBundleWithoutSshUserGetsOsLoginUser() {
    when(mockCloudQueryHelper.getOsLoginSshUser(any())).thenReturn(Optional.of("sa_1234567890"));
    assertEquals("sa_1234567890", createBundle(null));
  }

  @Test
  public void testBundleWithoutSshUserGetsCloudDefault() {
    assertEquals(CloudType.gcp.getSshUser(), createBundle(""));
  }

  @Test
  public void testBundleKeepsItsSshUser() {
    when(mockCloudQueryHelper.getOsLoginSshUser(any())).thenReturn(Optional.of("sa_1234567890"));
    assertEquals("ubuntu", createBundle("ubuntu"));
  }
}
