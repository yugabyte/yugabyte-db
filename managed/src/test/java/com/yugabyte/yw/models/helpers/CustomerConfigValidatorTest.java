// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers;

import static com.yugabyte.yw.common.AWSUtil.AWS_ACCESS_KEY_ID_FIELDNAME;
import static com.yugabyte.yw.common.AWSUtil.AWS_SECRET_ACCESS_KEY_FIELDNAME;
import static com.yugabyte.yw.common.AZUtil.AZURE_STORAGE_SAS_TOKEN_FIELDNAME;
import static com.yugabyte.yw.common.GCPUtil.GCS_CREDENTIALS_JSON_FIELDNAME;
import static com.yugabyte.yw.common.ThrownMatcher.thrown;
import static com.yugabyte.yw.models.configs.CustomerConfig.ALERTS_PREFERENCES;
import static com.yugabyte.yw.models.configs.validators.ConfigDataValidator.fieldFullName;
import static com.yugabyte.yw.models.helpers.CustomerConfigConsts.BACKUP_LOCATION_FIELDNAME;
import static com.yugabyte.yw.models.helpers.CustomerConfigConsts.NAME_AZURE;
import static com.yugabyte.yw.models.helpers.CustomerConfigConsts.NAME_GCS;
import static com.yugabyte.yw.models.helpers.CustomerConfigConsts.NAME_NFS;
import static com.yugabyte.yw.models.helpers.CustomerConfigConsts.NAME_S3;
import static com.yugabyte.yw.models.helpers.CustomerConfigConsts.REGION_FIELDNAME;
import static com.yugabyte.yw.models.helpers.CustomerConfigConsts.REGION_LOCATIONS_FIELDNAME;
import static com.yugabyte.yw.models.helpers.CustomerConfigConsts.REGION_LOCATION_FIELDNAME;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.mockito.ArgumentMatchers.nullable;
import static org.mockito.Mockito.any;
import static org.mockito.Mockito.anyBoolean;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.doCallRealMethod;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.azure.core.http.rest.PagedIterable;
import com.azure.core.util.BinaryData;
import com.azure.storage.blob.BlobClient;
import com.azure.storage.blob.BlobContainerClient;
import com.azure.storage.blob.models.BlobItem;
import com.azure.storage.blob.models.BlobStorageException;
import com.azure.storage.blob.models.ListBlobsOptions;
import com.azure.storage.blob.specialized.BlobInputStream;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.api.gax.paging.Page;
import com.google.cloud.storage.Blob;
import com.google.cloud.storage.BlobId;
import com.google.cloud.storage.Storage;
import com.google.cloud.storage.Storage.BlobListOption;
import com.google.cloud.storage.StorageException;
import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.common.*;
import com.yugabyte.yw.common.CloudUtil.ExtraPermissionToValidate;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.customer.config.CustomerConfigService;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.configs.CustomerConfig.ConfigType;
import com.yugabyte.yw.models.configs.StubbedCustomerConfigValidator;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.UUID;
import java.util.stream.Stream;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import junitparams.converters.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.invocation.InvocationOnMock;
import org.mockito.junit.MockitoJUnit;
import org.mockito.junit.MockitoRule;
import org.mockito.stubbing.Answer;
import play.libs.Json;
import software.amazon.awssdk.core.ResponseBytes;
import software.amazon.awssdk.core.ResponseInputStream;
import software.amazon.awssdk.core.sync.RequestBody;
import software.amazon.awssdk.services.s3.S3Client;
import software.amazon.awssdk.services.s3.model.DeleteObjectRequest;
import software.amazon.awssdk.services.s3.model.DeleteObjectResponse;
import software.amazon.awssdk.services.s3.model.GetObjectRequest;
import software.amazon.awssdk.services.s3.model.GetObjectResponse;
import software.amazon.awssdk.services.s3.model.ListObjectsV2Request;
import software.amazon.awssdk.services.s3.model.ListObjectsV2Response;
import software.amazon.awssdk.services.s3.model.PutObjectRequest;
import software.amazon.awssdk.services.s3.model.S3Exception;
import software.amazon.awssdk.services.s3.model.S3Object;

@Slf4j
@RunWith(JUnitParamsRunner.class)
public class CustomerConfigValidatorTest extends FakeDBApplication {

  @Rule public MockitoRule rule = MockitoJUnit.rule();

  private CustomerConfigValidator customerConfigValidator;

  private List<String> allowedBuckets = new ArrayList<>();

  @Before
  public void setUp() {
    customerConfigValidator =
        new StubbedCustomerConfigValidator(
            app.injector().instanceOf(BeanValidator.class),
            allowedBuckets,
            mockStorageUtilFactory,
            app.injector().instanceOf(RuntimeConfGetter.class),
            mockAWSUtil,
            mockAZUtil,
            mockGCPUtil,
            mockOCIUtil);
    when(mockStorageUtilFactory.getCloudUtil("AZ")).thenReturn(mockAZUtil);
    doCallRealMethod().when(mockAWSUtil).getRegionLocationsMap(any());
    doCallRealMethod().when(mockGCPUtil).getRegionLocationsMap(any());
    doCallRealMethod()
        .when(mockAWSUtil)
        .getCloudLocationInfo(nullable(String.class), any(), nullable(String.class));
    doCallRealMethod()
        .when(mockGCPUtil)
        .getCloudLocationInfo(nullable(String.class), any(), nullable(String.class));
  }

  @Test
  // @formatter:off
  @Parameters({
    "NFS, BACKUP_LOCATION, /tmp, true",
    "NFS, BACKUP_LOCATION, tmp, false",
    "NFS, BACKUP_LOCATION, /mnt/storage, true",
    "NFS, BACKUP_LOCATION, //, true",
    "NFS, BACKUP_LOCATION, $(ping -c1 google.com.ru > /tmp/ping_log)/tmp/some/nfs/dir, false",
    "NFS, BACKUP_LOCATION,, false",
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com/test/itest, true",
    "S3, AWS_HOST_BASE, s3://backups.yugabyte.com/test/itest, false", // BACKUP_LOCATION undefined
    "S3, BACKUP_LOCATION, s3.amazonaws.com, false",
    "S3, BACKUP_LOCATION, ftp://s3.amazonaws.com, false",
    "S3, BACKUP_LOCATION,, false",
    "GCS, BACKUP_LOCATION, gs://itest-backup, true",
    "GCS, BACKUP_LOCATION, gs://itest-backup/test, true",
    "GCS, BACKUP_LOCATION, gs://itest_backup, true",
    "GCS, BACKUP_LOCATION, gs://itest_backup_1, true",
    "GCS, BACKUP_LOCATION, gs://itest_backup_, false",
    "GCS, BACKUP_LOCATION, https://storage.googleapis.com/itest-backup/test, true",
    "GCS, BACKUP_LOCATION, gcp.test.com, false",
    "GCS, BACKUP_LOCATION, ftp://gcp.test.com, false",
    "GCS, BACKUP_LOCATION,, false",
    "AZ, BACKUP_LOCATION, https://www.microsoft.com/azure, true",
    "AZ, BACKUP_LOCATION, http://www.microsoft.com/azure, false",
    "AZ, BACKUP_LOCATION, www.microsoft.com/azure, false",
    "AZ, BACKUP_LOCATION, ftp://www.microsoft.com/azure, false",
    "AZ, BACKUP_LOCATION,, false",
  })
  // @formatter:on
  public void testValidateDataContent_Storage_OneParamToCheck(
      String storageType, String fieldName, String fieldValue, boolean expectedResult) {
    ObjectNode data = Json.newObject().put(fieldName, fieldValue);
    addRequiredCredentials(storageType, data);
    CustomerConfig config = createConfig(ConfigType.STORAGE, storageType, data);
    if (expectedResult) {
      if (fieldValue.length() > 5) {
        String strippedValue;
        if (fieldValue.startsWith("https://storage.googleapis.com/")) {
          strippedValue = fieldValue.substring(31);
        } else {
          strippedValue = fieldValue.substring(5);
        }
        allowedBuckets.add(strippedValue.split("/", 2)[0]);
      }
      customerConfigValidator.validateConfig(config);
    } else {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(PlatformServiceException.class));
    }
  }

  private void addRequiredCredentials(String storageType, ObjectNode data) {
    if (storageType.equals("AZ")) {
      data.put(AZURE_STORAGE_SAS_TOKEN_FIELDNAME, "XXXXX");
    } else if (storageType.equals("GCS")) {
      data.put(GCS_CREDENTIALS_JSON_FIELDNAME, "{}");
    } else if (storageType.equals("S3")) {
      data.put(AWS_ACCESS_KEY_ID_FIELDNAME, "XXXXX");
      data.put(AWS_SECRET_ACCESS_KEY_FIELDNAME, "XXXXX");
    }
  }

  @Test
  // @formatter:off
  @Parameters({
    // location - correct, aws_host_base - empty -> allowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com/test/itest, AWS_HOST_BASE,, true",
    // location - correct, aws_host_base - incorrect -> disallowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com/test/itest, "
        + "AWS_HOST_BASE, ftp://s3.amazonaws.com, false",
    // location - correct, aws_host_base - correct -> allowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com/test/itest, "
        + "AWS_HOST_BASE, s3.amazonaws.com, true",
    // location - correct, aws_host_base - correct -> allowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, AWS_HOST_BASE, s3.amazonaws.com, true",
    // location - correct, aws_host_base - incorrect(443 port not allowed) -> disallowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, AWS_HOST_BASE, s3.amazonaws.com:443, false",
    // location - correct, aws_host_base - correct -> allowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, AWS_HOST_BASE, minio.rmn.local:30000, true",
    // location - correct, aws_host_base - correct -> allowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, AWS_HOST_BASE, minio.rmn.somethingabc:30000,"
        + " true",
    // location - correct, aws_host_base - correct -> allowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, AWS_HOST_BASE, cp2dsuprism1.iaas.opssg:30000,"
        + " true",
    // location - correct, aws_host_base - correct -> allowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, AWS_HOST_BASE, minio.rmn.somethingabc,"
        + " true",
    // location - correct, aws_host_base - correct -> allowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, AWS_HOST_BASE, cp2dsuprism1.iaas.opssg,"
        + " true",
    // location - correct, aws_host_base - correct -> allowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, AWS_HOST_BASE, https://s3.amazonaws.com, true",
    // location - correct, aws_host_base - incorrect(443 port not allowed) -> disallowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, "
        + " AWS_HOST_BASE, https://s3.amazonaws.com:443, false",
    // location - correct, aws_host_base(negative port value) - incorrect -> disallowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, "
        + " AWS_HOST_BASE, http://s3.amazonaws.com:-443, false",
    // location - correct, aws_host_base(negative port value) - incorrect -> disallowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com, AWS_HOST_BASE, s3.amazonaws.com:-443, false",
    // location - correct, aws_host_base - correct -> allowed
    "S3, BACKUP_LOCATION, s3://backups.yugabyte.com/test/itest, "
        + "AWS_HOST_BASE, cloudstorage.onefs.dell.com, true",
    // location - incorrect, aws_host_base - correct -> disallowed
    "S3, BACKUP_LOCATION, ftp://backups.yugabyte.com/test/itest, "
        + "AWS_HOST_BASE, s3.amazonaws.com, false",
    // location - incorrect, aws_host_base - empty -> disallowed
    "S3, BACKUP_LOCATION, ftp://backups.yugabyte.com/test/itest, AWS_HOST_BASE,, false",
    // location - empty, aws_host_base - correct -> disallowed
    "S3, BACKUP_LOCATION,, AWS_HOST_BASE, s3.amazonaws.com, false",
    // location - empty, aws_host_base - empty -> disallowed
    "S3, BACKUP_LOCATION,, AWS_HOST_BASE,, false",
  })
  // @formatter:on
  public void testValidateDataContent_Storage_TwoParamsToCheck(
      String storageType,
      String fieldName1,
      String fieldValue1,
      String fieldName2,
      String fieldValue2,
      boolean expectedResult) {
    ObjectNode data = Json.newObject();
    data.put(fieldName1, fieldValue1);
    data.put(fieldName2, fieldValue2);
    addRequiredCredentials(storageType, data);
    CustomerConfig config = createConfig(ConfigType.STORAGE, storageType, data);
    if (expectedResult) {
      allowedBuckets.add(fieldValue1.substring(5).split("/", 2)[0]);
      customerConfigValidator.validateConfig(config);
    } else {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(PlatformServiceException.class));
    }
  }

  @Parameters({
    // Check invalid AWS Credentials -> disallowed.
    "s3://test, The AWS Access Key Id you provided does not exist in our records., true",
    // BACKUP_LOCATION - incorrect -> disallowed.
    "https://abc, Invalid s3UriPath format: https://abc, false",
    // Valid case.
    "s3://test, null, false",
  })
  @Test
  public void testValidateDataContent_Storage_S3PreflightCheckValidator(
      String backupLocation, @Nullable String expectedMessage, boolean refuseKeys) {
    ((StubbedCustomerConfigValidator) customerConfigValidator).setRefuseKeys(refuseKeys);
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, backupLocation);
    data.put(AWS_ACCESS_KEY_ID_FIELDNAME, "testAccessKey");
    data.put(AWS_SECRET_ACCESS_KEY_FIELDNAME, "SecretKey");
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_S3, data);
    if ((expectedMessage != null) && !expectedMessage.equals("")) {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(
              PlatformServiceException.class,
              "errorJson: {\""
                  + fieldFullName(BACKUP_LOCATION_FIELDNAME)
                  + "\":[\""
                  + expectedMessage
                  + "\"]}"));
    } else {
      allowedBuckets.add(backupLocation.substring(5).split("/", 2)[0]);
      customerConfigValidator.validateConfig(config);
    }
  }

  private CustomerConfig createS3Config(String bucketName) {
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "s3://" + bucketName);
    data.put(AWS_ACCESS_KEY_ID_FIELDNAME, "testAccessKey");
    data.put(AWS_SECRET_ACCESS_KEY_FIELDNAME, "SecretKey");
    return createConfig(ConfigType.STORAGE, NAME_S3, data);
  }

  @Test
  public void testValidateDataContent_Storage_S3PreflightCheckValidatorCRUDUnsupportedPermission() {
    String bucket = "test";
    S3Client client = mock(S3Client.class);
    doCallRealMethod()
        .when(mockAWSUtil)
        .validateOnBucket(
            client, bucket, "", ImmutableList.of(ExtraPermissionToValidate.NULL), false);
    assertThat(
        () ->
            mockAWSUtil.validateOnBucket(
                client, bucket, "", ImmutableList.of(ExtraPermissionToValidate.NULL), false),
        thrown(
            PlatformServiceException.class,
            "Unsupported permission "
                + ExtraPermissionToValidate.NULL.toString()
                + " validation is not supported!"));
  }

  @Test
  public void testValidateDataContent_Stroage_S3PreflightCheckValidator_BucketCrudSuccess()
      throws IOException {
    String bucketName = "test";
    CustomerConfig config = createS3Config(bucketName);
    S3Client client = ((StubbedCustomerConfigValidator) customerConfigValidator).s3Client;

    doCallRealMethod()
        .when(mockAWSUtil)
        .validateOnBucket(
            client,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockAWSUtil.getRandomUUID()).thenReturn(myUUID);

    S3Object object = mock(S3Object.class);
    ResponseInputStream<GetObjectResponse> inputStream = mock(ResponseInputStream.class);

    String incorrectData = "notdummy";

    doAnswer(
            new Answer() {
              @Override
              public Object answer(InvocationOnMock invocation) {
                Object[] args = invocation.getArguments();
                byte[] data = (byte[]) args[0];
                byte[] content = CloudUtil.DUMMY_DATA.getBytes();
                System.arraycopy(content, 0, data, 0, content.length);
                return null;
              }
            })
        .when(inputStream)
        .read(any());

    when(client.getObject(any(GetObjectRequest.class))).thenReturn(inputStream);

    S3Object objSummary = mock(S3Object.class);
    when(objSummary.key()).thenReturn(fileName);
    List<S3Object> objSummaryList = new ArrayList<>(); // List.of(objSummary);
    objSummaryList.add(objSummary);

    ListObjectsV2Response mockObjectListing = mock(ListObjectsV2Response.class);
    when(mockObjectListing.contents()).thenReturn(objSummaryList);
    when(client.listObjectsV2(any(ListObjectsV2Request.class))).thenReturn(mockObjectListing);

    ResponseBytes<GetObjectResponse> mockResponseBytes = mock(ResponseBytes.class);
    when(mockResponseBytes.asUtf8String()).thenReturn("dummy-text");

    when(client.getObjectAsBytes(any(GetObjectRequest.class))).thenReturn(mockResponseBytes);

    when(client.deleteObject(any(DeleteObjectRequest.class)))
        .thenAnswer(
            invocation -> {
              DeleteObjectRequest req = invocation.getArgument(0);
              objSummaryList.removeIf(obj -> obj.key().equals(req.key()));
              return DeleteObjectResponse.builder().build();
            });

    customerConfigValidator.validateConfig(config);
  }

  @Test
  public void testValidateDataContent_Stroage_S3PreflightCheckValidator_BucketCrudFailCreate() {
    String bucketName = "test";
    CustomerConfig config = createS3Config(bucketName);
    S3Client client = ((StubbedCustomerConfigValidator) customerConfigValidator).s3Client;

    doCallRealMethod()
        .when(mockAWSUtil)
        .validateOnBucket(
            client,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockAWSUtil.getRandomUUID()).thenReturn(myUUID);

    doThrow(S3Exception.builder().message("Put object failed").build())
        .when(client)
        .putObject(any(PutObjectRequest.class), any(RequestBody.class));

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(PlatformServiceException.class));
  }

  @Test
  public void testValidateDataContent_Stroage_S3PreflightCheckValidator_BucketCrudFailRead()
      throws IOException {
    String bucketName = "test";
    CustomerConfig config = createS3Config(bucketName);
    S3Client client = ((StubbedCustomerConfigValidator) customerConfigValidator).s3Client;

    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockAWSUtil.getRandomUUID()).thenReturn(myUUID);

    doCallRealMethod()
        .when(mockAWSUtil)
        .validateOnBucket(
            client,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    S3Object object = mock(S3Object.class);
    ResponseInputStream<GetObjectResponse> inputStream = mock(ResponseInputStream.class);

    String incorrectData = "notdummy";

    doAnswer(
            new Answer() {
              @Override
              public Object answer(InvocationOnMock invocation) {
                Object[] args = invocation.getArguments();
                byte[] data = (byte[]) args[0];
                byte[] content = incorrectData.getBytes();
                System.arraycopy(content, 0, data, 0, content.length);
                return null;
              }
            })
        .when(inputStream)
        .read(any());
    when(client.getObject(any(GetObjectRequest.class))).thenReturn(inputStream);

    ResponseBytes<GetObjectResponse> mockResponseBytes = mock(ResponseBytes.class);
    when(mockResponseBytes.asUtf8String()).thenReturn("dummy-text");
    when(client.getObjectAsBytes(any(GetObjectRequest.class))).thenReturn(mockResponseBytes);

    byte[] tmp = new byte[CloudUtil.DUMMY_DATA.getBytes().length];
    byte[] content = incorrectData.getBytes();
    System.arraycopy(content, 0, tmp, 0, content.length);

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(
            PlatformServiceException.class,
            "Test object " + fileName + " was not found in bucket test objects list."));
  }

  @Test
  public void testValidateDataContent_Stroage_S3PreflightCheckValidator_BucketCrudFailList()
      throws IOException {
    String bucketName = "test";
    CustomerConfig config = createS3Config(bucketName);
    S3Client client = ((StubbedCustomerConfigValidator) customerConfigValidator).s3Client;

    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockAWSUtil.getRandomUUID()).thenReturn(myUUID);

    doCallRealMethod()
        .when(mockAWSUtil)
        .validateOnBucket(
            client,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    S3Object object = mock(S3Object.class);
    ResponseInputStream<GetObjectResponse> inputStream = mock(ResponseInputStream.class);

    String incorrectData = "notdummy";

    doAnswer(
            new Answer() {
              @Override
              public Object answer(InvocationOnMock invocation) {
                Object[] args = invocation.getArguments();
                byte[] data = (byte[]) args[0];
                byte[] content = CloudUtil.DUMMY_DATA.getBytes();
                System.arraycopy(content, 0, data, 0, content.length);
                return null;
              }
            })
        .when(inputStream)
        .read(any());

    when(client.getObject(any(GetObjectRequest.class))).thenReturn(inputStream);

    List<S3Object> objSummaryList = new ArrayList<>();
    ListObjectsV2Response mockObjectListing = mock(ListObjectsV2Response.class);
    when(mockObjectListing.contents()).thenReturn(objSummaryList);
    when(client.listObjectsV2(any(ListObjectsV2Request.class))).thenReturn(mockObjectListing);

    ResponseBytes<GetObjectResponse> mockResponseBytes = mock(ResponseBytes.class);
    when(mockResponseBytes.asUtf8String()).thenReturn("dummy-text");
    when(client.getObjectAsBytes(any(GetObjectRequest.class))).thenReturn(mockResponseBytes);

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(
            PlatformServiceException.class,
            "Test object " + fileName + " was not found in bucket test objects list."));
  }

  @Test
  public void testValidateDataContent_Stroage_S3PreflightCheckValidator_BucketCrudFailDelete()
      throws IOException {
    String bucketName = "test";
    CustomerConfig config = createS3Config(bucketName);
    S3Client client = ((StubbedCustomerConfigValidator) customerConfigValidator).s3Client;

    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockAWSUtil.getRandomUUID()).thenReturn(myUUID);

    doCallRealMethod()
        .when(mockAWSUtil)
        .validateOnBucket(
            client,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    S3Object object = mock(S3Object.class);
    ResponseInputStream<GetObjectResponse> inputStream = mock(ResponseInputStream.class);

    String incorrectData = "notdummy";

    when(client.getObject(any(GetObjectRequest.class))).thenReturn(inputStream);

    doAnswer(
            new Answer() {
              @Override
              public Object answer(InvocationOnMock invocation) {
                Object[] args = invocation.getArguments();
                byte[] data = (byte[]) args[0];
                byte[] content = CloudUtil.DUMMY_DATA.getBytes();
                System.arraycopy(content, 0, data, 0, content.length);
                return null;
              }
            })
        .when(inputStream)
        .read(any());

    S3Object mockS3Object = S3Object.builder().key(fileName).build();
    List<S3Object> objSummaryList = new ArrayList<>();
    objSummaryList.add(mockS3Object);

    ListObjectsV2Response mockObjectListing = mock(ListObjectsV2Response.class);
    when(mockObjectListing.contents()).thenReturn(objSummaryList);
    when(client.listObjectsV2(any(ListObjectsV2Request.class))).thenReturn(mockObjectListing);

    ResponseBytes<GetObjectResponse> mockResponseBytes = mock(ResponseBytes.class);
    when(mockResponseBytes.asUtf8String()).thenReturn("dummy-text");
    when(client.getObjectAsBytes(any(GetObjectRequest.class))).thenReturn(mockResponseBytes);

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(
            PlatformServiceException.class,
            "Test object " + fileName + " was found in bucket " + bucketName));
  }

  @Parameters({
    // Valid case with location URL equal to backup URL.
    "s3://test, null",
    // Valid case with location URL different from backup URL.
    "s3://test2, null",
    // Invalid location URL (wrong format).
    "ftp://test2, Invalid field value 'ftp://test2'"
  })
  @Test
  public void testValidateDataContent_Storage_S3PreflightCheckValidator_RegionLocation(
      String regionLocation, @Nullable String expectedMessage) {
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "s3://test");
    allowedBuckets.add("test");
    data.put(AWS_ACCESS_KEY_ID_FIELDNAME, "testAccessKey");
    data.put(AWS_SECRET_ACCESS_KEY_FIELDNAME, "SecretKey");

    ObjectMapper mapper = new ObjectMapper();
    ArrayNode regionLocations = mapper.createArrayNode();

    ObjectNode regionData = Json.newObject();
    regionData.put(CustomerConfigConsts.REGION_FIELDNAME, "eu");
    regionData.put(REGION_LOCATION_FIELDNAME, regionLocation);
    regionLocations.add(regionData);
    data.put(REGION_LOCATIONS_FIELDNAME, regionLocations);

    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_S3, data);
    if ((expectedMessage != null) && !expectedMessage.equals("")) {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(
              PlatformServiceException.class,
              "errorJson: {\""
                  + fieldFullName(REGION_LOCATION_FIELDNAME)
                  + "\":[\""
                  + expectedMessage
                  + "\"]}"));
    } else {
      allowedBuckets.add(regionLocation.substring(5).split("/", 2)[0]);
      customerConfigValidator.validateConfig(config);
    }
  }

  @Parameters({
    // Check empty GCP Credentials Json -> disallowed.
    "gs://test, {}, Invalid GCP Credential Json., true",
    // Valid case.
    "gs://test, {}, null, false",
    // Valid case.
    "https://storage.googleapis.com/, {}, null, false"
  })
  @Test
  public void testValidateDataContent_Storage_GCSPreflightCheckValidator(
      String backupLocation,
      String credentialsJson,
      @Nullable String expectedMessage,
      boolean refuseCredentials) {
    ((StubbedCustomerConfigValidator) customerConfigValidator).setRefuseKeys(refuseCredentials);
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, backupLocation);
    data.put(GCS_CREDENTIALS_JSON_FIELDNAME, credentialsJson);
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_GCS, data);
    if ((expectedMessage != null) && !expectedMessage.equals("")) {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(
              PlatformServiceException.class,
              "errorJson: {\""
                  + fieldFullName(BACKUP_LOCATION_FIELDNAME)
                  + "\":[\""
                  + expectedMessage
                  + "\"]}"));
    } else {
      allowedBuckets.add(backupLocation);
      customerConfigValidator.validateConfig(config);
    }
  }

  private CustomerConfig createGcsIamConfig(boolean crossCloudFederation) {
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "gs://itest-backup");
    data.put("USE_GCP_IAM", true);
    if (crossCloudFederation) {
      data.put("USE_CROSS_CLOUD_FEDERATION", true);
    }
    return createConfig(ConfigType.STORAGE, NAME_GCS, data);
  }

  /** YBA off GCP has no identity for USE_GCP_IAM: refuse at save instead of failing deletes. */
  @Test
  public void testValidateDataContent_Storage_GCS_IamWithoutHostCredentialsIsRejected() {
    when(mockGCPUtil.hostHasGcpCredentials()).thenReturn(false);
    assertThat(
        () -> customerConfigValidator.validateConfig(createGcsIamConfig(false)),
        thrown(
            PlatformServiceException.class,
            containsString("USE_GCP_IAM gives YBA no credentials for this bucket")));
    // The check ran before any bucket probe.
    verify(mockGCPUtil, never()).validateOnBucket(any(), any(), any(), any(), anyBoolean());
  }

  /** The credentials check does not refuse the edit of a saved config. */
  @Test
  public void testValidateDataContent_Storage_GCS_IamWithoutHostCredentialsSavedConfigSkipsCheck() {
    when(mockGCPUtil.hostHasGcpCredentials()).thenReturn(false);
    // Returning normally proves the credentials check did not stop the edit.
    customerConfigValidator.validateConfig(createGcsIamConfig(false), createGcsIamConfig(false));
  }

  @Test
  public void testValidateDataContent_Storage_GCS_CrossCloudFederationSkipsProbe() {
    ((StubbedCustomerConfigValidator) customerConfigValidator).setRefuseKeys(true);
    // refuseKeys fails any probe, so returning proves the skip.
    customerConfigValidator.validateConfig(createGcsIamConfig(true));
  }

  @Test
  public void testValidateDataContent_Storage_GCS_IamProbesBucket() throws IOException {
    when(mockGCPUtil.hostHasGcpCredentials()).thenReturn(true);
    UUID myUUID = UUID.randomUUID();
    when(mockGCPUtil.getRandomUUID()).thenReturn(myUUID);
    String fileName = myUUID + ".txt";
    Storage storage = ((StubbedCustomerConfigValidator) customerConfigValidator).gcpStorage;
    setupGCPReadValidation(storage, false, null, "itest-backup", fileName);
    setupGCPListAndDeleteValidation(storage, "itest-backup", fileName, false, false);

    customerConfigValidator.validateConfig(createGcsIamConfig(false));
    // The probe reached the delete step; returning normally proves it passed.
    verify(storage).delete(BlobId.of("itest-backup", fileName));
  }

  @Test
  public void testValidateDataContent_Storage_GCS_IamMissingGrantFails() {
    when(mockGCPUtil.hostHasGcpCredentials()).thenReturn(true);
    when(mockGCPUtil.getRandomUUID()).thenReturn(UUID.randomUUID());
    doCallRealMethod().when(mockGCPUtil).validateOnBucket(any(), any(), any(), any(), anyBoolean());
    String message =
        "yba@proj.iam.gserviceaccount.com does not have storage.objects.create access to the"
            + " Google Cloud Storage object.";
    Storage storage = ((StubbedCustomerConfigValidator) customerConfigValidator).gcpStorage;
    doThrow(new StorageException(403, message)).when(storage).create(any(), any(byte[].class));

    assertThat(
        () -> customerConfigValidator.validateConfig(createGcsIamConfig(false)),
        thrown(
            PlatformServiceException.class,
            "errorJson: {\""
                + fieldFullName(BACKUP_LOCATION_FIELDNAME)
                + "\":[\""
                + message
                + "\"]}"));
  }

  @Test
  public void testValidateDataContent_Storage_S3_FederationConfigSkipsCredentialValidation() {
    // A cross-cloud federation S3 config (S3-on-GCP) must skip the credential/bucket check even
    // when creds are refused; only the URL format is validated.
    ((StubbedCustomerConfigValidator) customerConfigValidator).setRefuseKeys(true);
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "s3://itest-backup/test");
    data.put("IAM_INSTANCE_PROFILE", true);
    data.put("USE_CROSS_CLOUD_FEDERATION", true);
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_S3, data);
    // Does not throw despite refuseKeys=true.
    customerConfigValidator.validateConfig(config);
  }

  @Test
  public void testValidateDataContent_Storage_S3_FederationWithKeysIsRejected() {
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_S3, s3FederationWithKeys());
    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(
            PlatformServiceException.class,
            "errorJson: {\""
                + fieldFullName(AWS_ACCESS_KEY_ID_FIELDNAME)
                + "\":[\"AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY cannot be used together with"
                + " USE_CROSS_CLOUD_FEDERATION and IAM_INSTANCE_PROFILE, as YBA then uses its IAM"
                + " role and never the keys. Remove the keys, or set IAM_INSTANCE_PROFILE to false"
                + " so YBA uses them where it does not federate.\"]}"));
  }

  /** Without IAM_INSTANCE_PROFILE, the keys are YBA's own credential where it does not federate. */
  @Test
  public void testValidateDataContent_Storage_S3_FederationWithKeysWithoutIamRoleIsAccepted() {
    ObjectNode data = s3FederationWithKeys();
    data.put("IAM_INSTANCE_PROFILE", false);
    customerConfigValidator.validateConfig(createConfig(ConfigType.STORAGE, NAME_S3, data));
  }

  /** A config saved with keys, IAM_INSTANCE_PROFILE and federation still takes a rename. */
  @Test
  public void testValidateDataContent_Storage_S3_SavedFederationWithKeysCanBeRenamed() {
    ObjectNode data = s3FederationWithKeys();
    CustomerConfig saved = saveWithoutValidation(NAME_S3, data);
    customerConfigValidator.validateConfig(renamed(saved, data.deepCopy()), saved);
  }

  /** The edit path passes the saved config, so an edit through the service is exempt too. */
  @Test
  public void testValidateDataContent_Storage_S3_SavedFederationWithKeysCanBeEdited() {
    ObjectNode data = s3FederationWithKeys();
    CustomerConfig saved = saveWithoutValidation(NAME_S3, data);
    app.injector().instanceOf(CustomerConfigService.class).edit(renamed(saved, data.deepCopy()));
    assertEquals(
        "renamed-" + NAME_S3,
        CustomerConfig.get(saved.getCustomerUUID(), saved.getConfigUUID()).getConfigName());
  }

  /**
   * Saved data with a field the current class does not have, as an older YBA may have written, is
   * still read as the edit's baseline, so a rename that keeps the stored combination is accepted.
   */
  @Test
  public void testValidateDataContent_Storage_S3_SavedDataWithRemovedFieldKeepsExemption() {
    ObjectNode data = s3FederationWithKeys();
    ObjectNode savedData = data.deepCopy();
    savedData.put("REMOVED_FIELD", "value");
    CustomerConfig saved = saveWithoutValidation(NAME_S3, savedData);
    customerConfigValidator.validateConfig(renamed(saved, data), saved);
  }

  /** A create is checked as a new config, even when its body carries a saved config's UUID. */
  @Test
  public void testValidateDataContent_Storage_S3_CreateWithSavedConfigUuidIsRejected() {
    ObjectNode data = s3FederationWithKeys();
    CustomerConfig created = renamed(saveWithoutValidation(NAME_S3, data), data.deepCopy());
    CustomerConfigService service = app.injector().instanceOf(CustomerConfigService.class);
    assertThat(
        () -> service.create(created),
        thrown(PlatformServiceException.class, containsString("cannot be used together with")));
  }

  @Test
  public void testValidateDataContent_Storage_S3_EditAddingKeysToFederationIsRejected() {
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "s3://itest-backup/test");
    data.put("IAM_INSTANCE_PROFILE", true);
    data.put("USE_CROSS_CLOUD_FEDERATION", true);
    CustomerConfig saved = saveWithoutValidation(NAME_S3, data);
    ObjectNode edited = data.deepCopy();
    edited.put(AWS_ACCESS_KEY_ID_FIELDNAME, "testAccessKey");
    edited.put(AWS_SECRET_ACCESS_KEY_FIELDNAME, "SecretKey");
    CustomerConfig config = renamed(saved, edited);
    assertThat(
        () -> customerConfigValidator.validateConfig(config, saved),
        thrown(PlatformServiceException.class, containsString("cannot be used together with")));
  }

  /** A config saved with both a JSON key and USE_GCP_IAM still takes a rename. */
  @Test
  public void testValidateDataContent_Storage_GCS_SavedJsonWithGcpIamCanBeRenamed() {
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "gs://itest-backup/test");
    data.put(GCS_CREDENTIALS_JSON_FIELDNAME, "{}");
    data.put("USE_GCP_IAM", true);
    CustomerConfig saved = saveWithoutValidation(NAME_GCS, data);
    customerConfigValidator.validateConfig(renamed(saved, data.deepCopy()), saved);
  }

  @Test
  public void testValidateDataContent_Storage_GCS_JsonWithGcpIamIsRejected() {
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "gs://itest-backup/test");
    data.put(GCS_CREDENTIALS_JSON_FIELDNAME, "{}");
    data.put("USE_GCP_IAM", true);
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_GCS, data);
    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(
            PlatformServiceException.class,
            containsString("Must pass only one of 'GCS_CREDENTIALS_JSON' or 'USE_GCP_IAM'.")));
  }

  /** Without USE_GCP_IAM, the JSON key is the federated config's credential, for YBA too. */
  @Test
  public void testValidateDataContent_Storage_GCS_FederationWithJsonWithoutGcpIamIsAccepted() {
    customerConfigValidator.validateConfig(
        createConfig(ConfigType.STORAGE, NAME_GCS, gcsFederationWithJson()));
  }

  /** A config saved with federation, a JSON key and USE_GCP_IAM still takes a rename. */
  @Test
  public void testValidateDataContent_Storage_GCS_SavedFederationWithJsonAndGcpIamCanBeRenamed() {
    ObjectNode data = gcsFederationWithJson();
    data.put("USE_GCP_IAM", true);
    CustomerConfig saved = saveWithoutValidation(NAME_GCS, data);
    customerConfigValidator.validateConfig(renamed(saved, data.deepCopy()), saved);
  }

  /**
   * A config saved with a JSON key and USE_GCP_IAM is exempt from the key-with-IAM rule, but an
   * edit that turns on federation is rejected: the DB nodes would still use the key.
   */
  @Test
  public void testValidateDataContent_Storage_GCS_EditAddingFederationToJsonWithGcpIamIsRejected() {
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "gs://test");
    data.put(GCS_CREDENTIALS_JSON_FIELDNAME, "{}");
    data.put("USE_GCP_IAM", true);
    CustomerConfig saved = saveWithoutValidation(NAME_GCS, data);
    ObjectNode edited = data.deepCopy();
    edited.put("USE_CROSS_CLOUD_FEDERATION", true);
    CustomerConfig config = renamed(saved, edited);
    assertThat(
        () -> customerConfigValidator.validateConfig(config, saved),
        thrown(
            PlatformServiceException.class,
            containsString(
                "USE_CROSS_CLOUD_FEDERATION cannot be turned on while both GCS_CREDENTIALS_JSON"
                    + " and USE_GCP_IAM are set.")));
  }

  private static ObjectNode gcsFederationWithJson() {
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "gs://test");
    data.put(GCS_CREDENTIALS_JSON_FIELDNAME, "{}");
    data.put("USE_CROSS_CLOUD_FEDERATION", true);
    return data;
  }

  /** Keys that are never used: with IAM_INSTANCE_PROFILE, YBA uses its IAM role. */
  private static ObjectNode s3FederationWithKeys() {
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "s3://itest-backup/test");
    data.put(AWS_ACCESS_KEY_ID_FIELDNAME, "testAccessKey");
    data.put(AWS_SECRET_ACCESS_KEY_FIELDNAME, "SecretKey");
    data.put("IAM_INSTANCE_PROFILE", true);
    data.put("USE_CROSS_CLOUD_FEDERATION", true);
    return data;
  }

  /** Saves a storage config without validation, as an older YBA could have. */
  private CustomerConfig saveWithoutValidation(String name, ObjectNode data) {
    Customer customer = ModelFactory.testCustomer();
    ObjectNode formData = Json.newObject();
    formData.put("configName", "saved-" + name);
    formData.put("name", name);
    formData.put("type", ConfigType.STORAGE.name());
    formData.set("data", data);
    return CustomerConfig.createWithFormData(customer.getUuid(), formData);
  }

  /** A request that renames {@code saved} and carries {@code data}. */
  private CustomerConfig renamed(CustomerConfig saved, ObjectNode data) {
    CustomerConfig config = createConfig(ConfigType.STORAGE, saved.getName(), data);
    config.setCustomerUUID(saved.getCustomerUUID());
    config.setConfigUUID(saved.getConfigUUID());
    config.setConfigName("renamed-" + saved.getName());
    return config;
  }

  private void setupGCPReadValidation(
      Storage storage,
      boolean validationShouldFail,
      String incorrectData,
      String bucketName,
      String fileName)
      throws IOException {
    when(storage.readAllBytes(bucketName, fileName))
        .thenReturn((validationShouldFail ? incorrectData : CloudUtil.DUMMY_DATA).getBytes());
    doCallRealMethod()
        .when(mockGCPUtil)
        .validateOnBucket(
            storage,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);
  }

  private CustomerConfig createGcsConfig(String bucketName) {
    String backupLocation = "gs://" + bucketName;
    String credentialsJson = "{}";
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, backupLocation);
    data.put(GCS_CREDENTIALS_JSON_FIELDNAME, credentialsJson);
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_GCS, data);
    return config;
  }

  private void setupGCPListAndDeleteValidation(
      Storage storage,
      String bucketName,
      String fileName,
      boolean shouldListValidateFail,
      boolean shouldDeleteValidateFail) {
    Page<Blob> mockBlobPage = mock(Page.class);
    Iterable<Blob> mockIterable = mock(Iterable.class);
    List<Blob> blobList = new ArrayList<Blob>();
    when(mockIterable.spliterator()).thenAnswer(invocation -> blobList.spliterator());
    when(mockBlobPage.iterateAll()).thenReturn(mockIterable);
    when(storage.list(eq(bucketName), any())).thenReturn(mockBlobPage);

    Blob mockBlob = mock(Blob.class);
    when(mockBlob.getName()).thenReturn(fileName);

    if (!shouldListValidateFail) {
      blobList.add(mockBlob);
      when(storage.get(bucketName, fileName))
          .thenReturn(shouldDeleteValidateFail ? mockBlob : null);
      when(storage.delete(any(BlobId.class))).thenReturn(true);
    }
  }

  @Test
  public void
      testValidateDataContent_Storage_GCSPreflightCheckValidator_RegionLocationCrudSuccess() {
    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockGCPUtil.getRandomUUID()).thenReturn(myUUID);
    String bucketName = "test";

    CustomerConfig config = createGcsConfig(bucketName);
    Storage storage = ((StubbedCustomerConfigValidator) customerConfigValidator).gcpStorage;

    when(storage.readAllBytes(bucketName, fileName)).thenReturn(CloudUtil.DUMMY_DATA.getBytes());
    doCallRealMethod()
        .when(mockGCPUtil)
        .validateOnBucket(
            storage,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    Page<Blob> mockBlobPage = mock(Page.class);
    Iterable<Blob> mockIterable = mock(Iterable.class);
    List<Blob> blobList = new ArrayList<Blob>();
    when(mockIterable.spliterator()).thenAnswer(invocation -> blobList.spliterator());
    when(mockBlobPage.iterateAll()).thenReturn(mockIterable);
    when(storage.list(eq(bucketName), any())).thenReturn(mockBlobPage);

    Blob mockBlob = mock(Blob.class);
    when(mockBlob.getName()).thenReturn(fileName);

    blobList.add(mockBlob);
    when(storage.get(bucketName, fileName)).thenReturn(null);
    when(storage.delete(any(BlobId.class))).thenReturn(true);

    customerConfigValidator.validateConfig(config);
  }

  @Test
  public void
      testValidateDataContent_Storage_GCSPreflightCheckValidator_RegionLocationCrudCreateFail() {
    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockGCPUtil.getRandomUUID()).thenReturn(myUUID);
    String bucketName = "test";

    CustomerConfig config = createGcsConfig(bucketName);
    Storage storage = ((StubbedCustomerConfigValidator) customerConfigValidator).gcpStorage;

    doThrow(new StorageException(-1, "Upload failed"))
        .when(storage)
        .create(any(), any(byte[].class));

    when(storage.readAllBytes(bucketName, fileName)).thenReturn(CloudUtil.DUMMY_DATA.getBytes());
    doCallRealMethod()
        .when(mockGCPUtil)
        .validateOnBucket(
            storage,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(PlatformServiceException.class));
  }

  @Test
  public void
      testValidateDataContent_Storage_GCSPreflightCheckValidator_RegionLocationCrudReadFail() {
    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockGCPUtil.getRandomUUID()).thenReturn(myUUID);
    String bucketName = "test";

    CustomerConfig config = createGcsConfig(bucketName);
    Storage storage = ((StubbedCustomerConfigValidator) customerConfigValidator).gcpStorage;

    String incorrectData = "notdummy";
    byte[] tmp = new byte[CloudUtil.DUMMY_DATA.getBytes().length];
    byte[] content = incorrectData.getBytes();
    System.arraycopy(content, 0, tmp, 0, content.length);
    when(storage.readAllBytes(bucketName, fileName)).thenReturn(tmp);
    doCallRealMethod()
        .when(mockGCPUtil)
        .validateOnBucket(
            storage,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    assertCloudConfigValidationReadFailure(incorrectData, fileName, config);
  }

  @Test
  public void
      testValidateDataContent_Storage_GCSPreflightCheckValidator_RegionLocationCrudListFail() {
    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockGCPUtil.getRandomUUID()).thenReturn(myUUID);
    String bucketName = "test";

    CustomerConfig config = createGcsConfig(bucketName);
    Storage storage = ((StubbedCustomerConfigValidator) customerConfigValidator).gcpStorage;

    when(storage.readAllBytes(bucketName, fileName)).thenReturn(CloudUtil.DUMMY_DATA.getBytes());
    doCallRealMethod()
        .when(mockGCPUtil)
        .validateOnBucket(
            storage,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    Page<Blob> mockBlobPage = mock(Page.class);
    Iterable<Blob> mockIterable = mock(Iterable.class);
    List<Blob> blobList = new ArrayList<Blob>();
    when(mockIterable.spliterator()).thenAnswer(invocation -> blobList.spliterator());
    when(mockBlobPage.iterateAll()).thenReturn(mockIterable);
    when(storage.list(eq(bucketName), any())).thenReturn(mockBlobPage);

    Blob mockBlob = mock(Blob.class);
    when(mockBlob.getName()).thenReturn(fileName);

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(
            PlatformServiceException.class,
            "Created blob with name \"" + fileName + "\" not found in list."));
  }

  @Test
  public void
      testValidateDataContent_Storage_GCSPreflightCheckValidator_RegionLocationCrudDeleteFail() {
    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockGCPUtil.getRandomUUID()).thenReturn(myUUID);
    String bucketName = "test";

    CustomerConfig config = createGcsConfig(bucketName);
    Storage storage = ((StubbedCustomerConfigValidator) customerConfigValidator).gcpStorage;

    when(storage.readAllBytes(bucketName, fileName)).thenReturn(CloudUtil.DUMMY_DATA.getBytes());
    doCallRealMethod()
        .when(mockGCPUtil)
        .validateOnBucket(
            storage,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    Page<Blob> mockBlobPage = mock(Page.class);
    Iterable<Blob> mockIterable = mock(Iterable.class);
    List<Blob> blobList = new ArrayList<Blob>();
    when(mockIterable.spliterator()).thenAnswer(invocation -> blobList.spliterator());
    when(mockBlobPage.iterateAll()).thenReturn(mockIterable);
    when(storage.list(eq(bucketName), any())).thenReturn(mockBlobPage);

    Blob mockBlob = mock(Blob.class);
    when(mockBlob.getName()).thenReturn(fileName);

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(
            PlatformServiceException.class,
            "Created blob with name \"" + fileName + "\" not found in list."));

    blobList.add(mockBlob);
    when(storage.get(bucketName, fileName)).thenReturn(mockBlob);
    when(storage.delete(any(BlobId.class))).thenReturn(true);

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(
            PlatformServiceException.class,
            "Deleted blob \"" + fileName + "\" is still in the bucket."));
  }

  @Parameters({

    // Valid case.
    "gs://test, null",
    // Valid case.
    "gs://test2, null",
  })
  @Test
  public void testValidateDataContent_Storage_GCSPreflightCheckValidator_RegionLocation(
      String regionLocation, @Nullable String expectedMessage) {
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "gs://test");
    allowedBuckets.add("test");
    data.put(GCS_CREDENTIALS_JSON_FIELDNAME, "{}");

    ObjectMapper mapper = new ObjectMapper();
    ArrayNode regionLocations = mapper.createArrayNode();

    ObjectNode regionData = Json.newObject();
    regionData.put(REGION_FIELDNAME, "eu");
    regionData.put(REGION_LOCATION_FIELDNAME, regionLocation);
    regionLocations.add(regionData);
    data.put(REGION_LOCATIONS_FIELDNAME, regionLocations);

    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_GCS, data);
    if ((expectedMessage != null) && !expectedMessage.equals("")) {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(
              PlatformServiceException.class,
              "errorJson: {\""
                  + fieldFullName(REGION_LOCATION_FIELDNAME)
                  + "\":[\""
                  + expectedMessage
                  + "\"]}"));
    } else {
      allowedBuckets.add(regionLocation);
      customerConfigValidator.validateConfig(config);
    }
  }

  private CustomerConfig createAzureConfig() {
    String containerUrl = "https://storagetestazure.windows.net/container";
    String sasToken = "fakeToken";
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, containerUrl);
    data.put(AZUtil.AZURE_STORAGE_SAS_TOKEN_FIELDNAME, sasToken);
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_AZURE, data);
    return config;
  }

  private void setupAzureReadValidation(
      BlobContainerClient blobContainerClient,
      BlobClient blobClient,
      BlobInputStream blobIs,
      boolean shouldReadValidateFail,
      String incorrectData)
      throws IOException {
    when(blobContainerClient.getBlobClient(any())).thenReturn(blobClient);
    doCallRealMethod()
        .when(mockAZUtil)
        .validateOnBlobContainerClient(
            blobContainerClient,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            false);

    when(blobClient.openInputStream()).thenReturn(blobIs);

    doAnswer(
            new Answer() {
              @Override
              public Object answer(InvocationOnMock invocation) {
                Object[] args = invocation.getArguments();
                byte[] data = (byte[]) args[0];
                byte[] content =
                    shouldReadValidateFail
                        ? incorrectData.getBytes()
                        : CloudUtil.DUMMY_DATA.getBytes();
                System.arraycopy(content, 0, data, 0, content.length);
                return null;
              }
            })
        .when(blobIs)
        .read(any());
  }

  private Stream genListStream(BlobItem mockBlobItem) {
    List<BlobItem> list = new ArrayList<>();
    list.add(mockBlobItem);
    return list.stream();
  }

  private void setupAzureListAndDeleteValidation(
      BlobContainerClient blobContainerClient,
      BlobClient blobClient,
      boolean shouldListValidateFail,
      boolean shouldDeleteValidateFail,
      String fileName) {
    PagedIterable<BlobItem> mockIterable = mock(PagedIterable.class);
    when(blobContainerClient.listBlobs()).thenReturn(mockIterable);
    ArrayList<BlobItem> listBlobItems = new ArrayList<BlobItem>();
    BlobItem mockBlobItem = mock(BlobItem.class);
    when(mockBlobItem.getName()).thenReturn(fileName);
    when(mockIterable.spliterator()).thenAnswer(invocation -> listBlobItems.spliterator());

    if (!shouldListValidateFail) {
      listBlobItems.add(mockBlobItem);
      when(blobClient.exists()).thenReturn(shouldDeleteValidateFail);
    }
  }

  private void assertCloudConfigValidationReadFailure(
      String incorrectData, String fileName, CustomerConfig config) {
    byte[] tmp = new byte[CloudUtil.DUMMY_DATA.getBytes().length];
    byte[] content = incorrectData.getBytes();
    System.arraycopy(content, 0, tmp, 0, content.length);
    String expectedMsg =
        "Error reading test blob "
            + fileName
            + ", expected: \""
            + CloudUtil.DUMMY_DATA
            + "\", got: \""
            + new String(tmp)
            + "\"";
    log.error("SUS {} {}", expectedMsg, expectedMsg.length());
    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(PlatformServiceException.class, expectedMsg));
  }

  public void testValidateDataContent_Storage_AZPreflightCheckValidatorCRUDUnsupportedPermission() {
    BlobContainerClient bcc = mock(BlobContainerClient.class);
    doCallRealMethod()
        .when(mockAZUtil)
        .validateOnBlobContainerClient(
            bcc, "", ImmutableList.of(ExtraPermissionToValidate.NULL), false);
    assertThat(
        () ->
            mockAZUtil.validateOnBlobContainerClient(
                bcc, "", ImmutableList.of(ExtraPermissionToValidate.NULL), false),
        thrown(
            PlatformServiceException.class,
            "Unsupported permission "
                + ExtraPermissionToValidate.NULL.toString()
                + " validation is not supported!"));
  }

  @Parameters({
    "0", "1", "2", "3", "4",
  })
  @Test
  public void testValidateDataContent_Storage_AZPreflightCheckValidatorCRUD(
      int validationStepToFail) throws IOException {
    boolean shouldCreateValidateFail = validationStepToFail >= 1;
    boolean shouldReadValidateFail = validationStepToFail >= 2;
    boolean shouldListValidateFail = validationStepToFail >= 3;
    boolean shouldDeleteValidateFail = validationStepToFail >= 4;

    UUID myUUID = UUID.randomUUID();
    String fileName = myUUID.toString() + ".txt";
    when(mockAZUtil.getRandomUUID()).thenReturn(myUUID);

    CustomerConfig config = createAzureConfig();
    BlobClient blobClient = mock(BlobClient.class);
    BlobInputStream blobIs = mock(BlobInputStream.class);
    BlobContainerClient blobContainerClient =
        ((StubbedCustomerConfigValidator) customerConfigValidator).blobContainerClient;

    if (shouldCreateValidateFail) {
      doThrow(new BlobStorageException("Upload failed", null, null))
          .when(blobClient)
          .upload(any(BinaryData.class));
    }

    String incorrectData = "notdummy";
    setupAzureReadValidation(
        blobContainerClient, blobClient, blobIs, shouldReadValidateFail, incorrectData);

    setupAzureListAndDeleteValidation(
        blobContainerClient,
        blobClient,
        shouldListValidateFail,
        shouldDeleteValidateFail,
        fileName);

    if (shouldCreateValidateFail) {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(PlatformServiceException.class));
    } else if (shouldReadValidateFail) {
      assertCloudConfigValidationReadFailure(incorrectData, fileName, config);
    } else if (shouldListValidateFail) {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(
              PlatformServiceException.class,
              "Created blob with name \"" + fileName + "\" not found in list."));
    } else if (shouldDeleteValidateFail) {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(
              PlatformServiceException.class,
              "Deleted blob \"" + fileName + "\" is still in the container"));
    } else {
      customerConfigValidator.validateConfig(config);
    }
  }

  @Parameters({
    "https://stoe.ws.net/container, fakeToken, null, false",
    "https://stoe.ws.net, fakeToken, Invalid azUriPath format: https://stoe.ws.net, false",
    "http://stoe.ws.net, fakeToken, Invalid field value 'http://stoe.ws.net', false",
    "https://storagetestazure.windows.net/container, tttt, Invalid credentials!, true"
  })
  @Test
  public void testValidateDataContent_Storage_AZPreflightCheckValidator(
      String containerUrl,
      String sasToken,
      @Nullable String expectedMessage,
      boolean refuseCredentials)
      throws IOException {
    ((StubbedCustomerConfigValidator) customerConfigValidator).setRefuseKeys(refuseCredentials);

    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, containerUrl);
    data.put(AZUtil.AZURE_STORAGE_SAS_TOKEN_FIELDNAME, sasToken);
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_AZURE, data);
    if ((expectedMessage != null) && !expectedMessage.equals("")) {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(
              PlatformServiceException.class,
              "errorJson: {\""
                  + fieldFullName(BACKUP_LOCATION_FIELDNAME)
                  + "\":[\""
                  + expectedMessage
                  + "\"]}"));
    } else {
      customerConfigValidator.validateConfig(config);
    }
  }

  @Test
  public void testValidateDataContent_Storage_S3PreflightCheckValidator_ImmutableStorageOnlyLists()
      throws IOException {
    String bucketName = "test";
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "s3://" + bucketName);
    data.put(AWS_ACCESS_KEY_ID_FIELDNAME, "testAccessKey");
    data.put(AWS_SECRET_ACCESS_KEY_FIELDNAME, "SecretKey");
    data.put("IMMUTABLE_STORAGE", true);
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_S3, data);

    S3Client client = ((StubbedCustomerConfigValidator) customerConfigValidator).s3Client;
    doCallRealMethod()
        .when(mockAWSUtil)
        .validateOnBucket(
            client,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            true);
    // A read-only bucket.
    doThrow(S3Exception.builder().message("Access Denied").build())
        .when(client)
        .putObject(any(PutObjectRequest.class), any(RequestBody.class));

    customerConfigValidator.validateConfig(config);

    verify(client)
        .listObjectsV2(
            ListObjectsV2Request.builder().bucket(bucketName).prefix("").maxKeys(1).build());
    verify(client, times(0)).putObject(any(PutObjectRequest.class), any(RequestBody.class));
    verify(client, times(0)).getObjectAsBytes(any(GetObjectRequest.class));
    verify(client, times(0)).deleteObject(any(DeleteObjectRequest.class));
  }

  @Test
  public void
      testValidateDataContent_Storage_GCSPreflightCheckValidator_ImmutableStorageOnlyLists() {
    String bucketName = "test";
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "gs://" + bucketName);
    data.put(GCS_CREDENTIALS_JSON_FIELDNAME, "{}");
    data.put("IMMUTABLE_STORAGE", true);
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_GCS, data);

    Storage storage = ((StubbedCustomerConfigValidator) customerConfigValidator).gcpStorage;
    doCallRealMethod()
        .when(mockGCPUtil)
        .validateOnBucket(
            storage,
            bucketName,
            "",
            ImmutableList.of(ExtraPermissionToValidate.READ, ExtraPermissionToValidate.LIST),
            true);
    // A read-only bucket.
    doThrow(new StorageException(403, "no storage.objects.create access"))
        .when(storage)
        .create(any(), any(byte[].class));

    customerConfigValidator.validateConfig(config);

    verify(storage).list(eq(bucketName), any(BlobListOption[].class));
    verify(storage, times(0)).create(any(), any(byte[].class));
    verify(storage, times(0)).readAllBytes(any(), any());
    verify(storage, times(0)).delete(any(BlobId.class));
  }

  @Test
  public void
      testValidateDataContent_Storage_GCSPreflightCheckValidator_ImmutableStorageListFails() {
    String bucketName = "test";
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, "gs://" + bucketName);
    data.put(GCS_CREDENTIALS_JSON_FIELDNAME, "{}");
    data.put("IMMUTABLE_STORAGE", true);
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_GCS, data);

    Storage storage = ((StubbedCustomerConfigValidator) customerConfigValidator).gcpStorage;
    doCallRealMethod().when(mockGCPUtil).validateOnBucket(any(), any(), any(), any(), anyBoolean());
    String message = "The specified bucket does not exist.";
    doThrow(new StorageException(404, message))
        .when(storage)
        .list(eq(bucketName), any(BlobListOption[].class));

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(
            PlatformServiceException.class,
            "errorJson: {\""
                + fieldFullName(BACKUP_LOCATION_FIELDNAME)
                + "\":[\""
                + message
                + "\"]}"));
  }

  @Test
  public void testValidateDataContent_Storage_AZPreflightCheckValidator_ImmutableStorageOnlyLists()
      throws IOException {
    String containerUrl = "https://storagetestazure.windows.net/container";
    ObjectNode data = Json.newObject();
    data.put(BACKUP_LOCATION_FIELDNAME, containerUrl);
    data.put(AZUtil.AZURE_STORAGE_SAS_TOKEN_FIELDNAME, "fakeToken");
    data.put("IMMUTABLE_STORAGE", true);
    ObjectNode regionData = Json.newObject();
    regionData.put(REGION_FIELDNAME, "eastus");
    regionData.put(REGION_LOCATION_FIELDNAME, "https://storagetestazure.windows.net/regional");
    regionData.put(AZUtil.AZURE_STORAGE_SAS_TOKEN_FIELDNAME, "fakeRegionToken");
    data.set(REGION_LOCATIONS_FIELDNAME, Json.newArray().add(regionData));
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_AZURE, data);

    BlobContainerClient blobContainerClient =
        ((StubbedCustomerConfigValidator) customerConfigValidator).blobContainerClient;
    doCallRealMethod()
        .when(mockAZUtil)
        .validateOnBlobContainerClient(any(), any(), any(), anyBoolean());
    // Read-only containers.
    BlobClient blobClient = mock(BlobClient.class);
    doThrow(new BlobStorageException("This request is not authorized", null, null))
        .when(blobClient)
        .upload(any(BinaryData.class));
    when(blobContainerClient.getBlobClient(any())).thenReturn(blobClient);
    PagedIterable<BlobItem> mockIterable = mock(PagedIterable.class);
    when(mockIterable.iterator()).thenReturn(new ArrayList<BlobItem>().iterator());
    when(blobContainerClient.listBlobs(any(ListBlobsOptions.class), any()))
        .thenReturn(mockIterable);

    customerConfigValidator.validateConfig(config);

    // The backup location and the region location.
    verify(mockIterable, times(2)).iterator();
    verify(blobContainerClient, times(0)).getBlobClient(any());
  }

  @Parameters(method = "testValidateAlertsPreferencesEmailsParams")
  @Test
  public void testValidateAlertsPreferencesEmails(
      String emailAddresses, @Nullable String expectedMessage) {
    ObjectNode data = Json.newObject();
    data.put("alertingEmail", emailAddresses);
    CustomerConfig config = createConfig(ConfigType.ALERTS, ALERTS_PREFERENCES, data);
    if ((expectedMessage != null) && !expectedMessage.equals("")) {
      assertThat(
          () -> customerConfigValidator.validateConfig(config),
          thrown(
              PlatformServiceException.class,
              "errorJson: {\""
                  + fieldFullName("alertingEmail")
                  + "\":[\""
                  + expectedMessage
                  + "\"]}"));
    } else {
      customerConfigValidator.validateConfig(config);
    }
  }

  private Object[][] testValidateAlertsPreferencesEmailsParams() {
    return new Object[][] {
      {null, null},
      {"", null},
      {TestUtils.generateLongString(4001), "size must be between 0 and 4000"},
      {"qweqwe", "invalid email address qweqwe"},
      {"qwe@asd.com", null},
      {"qwe@asd.com,qweqwe", "invalid email address qweqwe"},
      {"qwe@asd.com,qwe1@asd.com", null}
    };
  }

  @Test
  public void testValidateConfig_SkipStorageValidationRuntimeConfig() {
    ((StubbedCustomerConfigValidator) customerConfigValidator).setRefuseKeys(true);
    CustomerConfig config = createS3Config("test");

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(PlatformServiceException.class));

    setSkipStorageValidation(true);

    customerConfigValidator.validateConfig(config);
  }

  @Test
  public void testValidateConfig_SkipStorageValidationKeepsFieldValidation() {
    setSkipStorageValidation(true);
    ObjectNode data = Json.newObject();
    data.put(AWS_ACCESS_KEY_ID_FIELDNAME, "testAccessKey");
    data.put(AWS_SECRET_ACCESS_KEY_FIELDNAME, "SecretKey");
    CustomerConfig config = createConfig(ConfigType.STORAGE, NAME_S3, data);

    // BACKUP_LOCATION is @NotNull on the data object, so bean validation rejects it even though
    // the storage validators are disarmed.
    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(PlatformServiceException.class));
  }

  @Test
  public void testValidateConfig_SkipStorageValidationLeavesNonStorageConfigsAlone() {
    setSkipStorageValidation(true);
    ObjectNode data = Json.newObject();
    data.put("alertingEmail", "qweqwe");
    CustomerConfig config = createConfig(ConfigType.ALERTS, ALERTS_PREFERENCES, data);

    assertThat(
        () -> customerConfigValidator.validateConfig(config),
        thrown(
            PlatformServiceException.class,
            "errorJson: {\""
                + fieldFullName("alertingEmail")
                + "\":[\"invalid email address qweqwe\"]}"));
  }

  @Test
  public void testValidateConfig_SkipStorageValidationKeepsNameConflictCheck() {
    setSkipStorageValidation(true);
    Customer customer = ModelFactory.testCustomer();
    ModelFactory.createNfsStorageConfig(customer, "TEST_NFS");

    CustomerConfig duplicate =
        new CustomerConfig()
            .setCustomerUUID(customer.getUuid())
            .setName(NAME_NFS)
            .setConfigName("TEST_NFS")
            .setType(ConfigType.STORAGE)
            .setData(Json.newObject().put(BACKUP_LOCATION_FIELDNAME, "/foo/bar"));

    assertThat(
        () -> customerConfigValidator.validateConfig(duplicate),
        thrown(
            PlatformServiceException.class,
            "errorJson: {\"configName\":[\"Configuration TEST_NFS already exists\"]}"));
  }

  private void setSkipStorageValidation(boolean value) {
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.skipStorageConfigValidation.getKey(), String.valueOf(value));
  }

  private CustomerConfig createConfig(ConfigType type, String name, ObjectNode data) {
    return new CustomerConfig()
        .setCustomerUUID(UUID.randomUUID())
        .setName(name)
        .setConfigName(name)
        .setType(type)
        .setData(data);
  }
}
