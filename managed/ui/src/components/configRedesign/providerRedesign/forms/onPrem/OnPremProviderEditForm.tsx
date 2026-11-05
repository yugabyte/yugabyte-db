import { useState } from 'react';
import { Box, CircularProgress, FormHelperText, Typography } from '@material-ui/core';
import { FormProvider, SubmitHandler, useForm } from 'react-hook-form';
import { array, mixed, object, string } from 'yup';
import { yupResolver } from '@hookform/resolvers/yup';
import { toast } from 'react-toastify';
import { useQuery } from 'react-query';
import { useTranslation } from 'react-i18next';

import {
  KeyPairManagement,
  NTPSetupType,
  ProviderCode,
  ProviderOperation,
  SshPrivateKeyInputType
} from '../../constants';
import { NTP_SERVER_REGEX } from '../constants';
import {
  ConfigureOnPremRegionModal,
  ConfigureOnPremRegionFormValues
} from '../configureRegion/ConfigureOnPremRegionModal';
import { ACCEPTABLE_CHARS } from '../../../../config/constants';
import { DeleteRegionModal } from '../../components/DeleteRegionModal';
import { FieldGroup } from '../components/FieldGroup';
import { FieldLabel } from '../components/FieldLabel';
import { FormContainer } from '../components/FormContainer';
import { FormField } from '../components/FormField';
import { NTPConfigField } from '../../components/NTPConfigField';
import { RegionList } from '../../components/RegionList';
import { RegionOperation } from '../configureRegion/constants';
import { YBButton } from '../../../../common/forms/fields';
import { YBInput, YBInputField, YBToggleField } from '../../../../../redesign/components';
import {
  useIsProviderValidationEnabled,
  addItem,
  constructAccessKeysEditPayload,
  deleteItem,
  editItem,
  generateLowerCaseAlphanumericId,
  getIsFieldDisabled,
  getIsFormDisabled,
  readFileAsText
} from '../utils';
import { EditProvider } from '../ProviderEditView';
import {
  findExistingRegion,
  findExistingZone,
  getDeletedRegions,
  getDeletedZones,
  getInUseAzs,
  getLatestAccessKey,
  getNtpSetupType
} from '../../utils';
import { VersionWarningBanner } from '../components/VersionWarningBanner';
import { getOnPremLocationOption } from '../configureRegion/utils';
import { UniverseItem } from '../../providerView/providerDetails/UniverseTable';
import { api, runtimeConfigQueryKey } from '../../../../../redesign/helpers/api';
import { YBErrorIndicator, YBLoading } from '../../../../common/indicators';
import { YBBanner, YBBannerVariant } from '../../../../common/descriptors';
import { RuntimeConfigKey } from '../../../../../redesign/helpers/constants';
import { SshPrivateKeyFormField } from '../../components/SshPrivateKeyField';
import {
  buildFederationPayload,
  federationFormValuesFromProvider,
  CrossCloudFederatedIamFields,
  FEDERATED_IAM_VALIDATION
} from '../components/CrossCloudFederatedIamFields';

import {
  OnPremAvailabilityZone,
  OnPremAvailabilityZoneMutation,
  OnPremProvider,
  OnPremRegion,
  OnPremRegionMutation,
  YBProviderMutation
} from '../../types';
import {
  hasNecessaryPerm,
  RbacValidator
} from '../../../../../redesign/features/rbac/common/RbacApiPermValidator';
import { ApiPermissionMap } from '../../../../../redesign/features/rbac/ApiAndUserPermMapping';
import { CloudType } from '../../../../../redesign/helpers/dtos';

interface OnPremProviderEditFormProps {
  editProvider: EditProvider;
  linkedUniverses: UniverseItem[];
  providerConfig: OnPremProvider;
}

export interface OnPremProviderEditFormFieldValues {
  dbNodePublicInternetAccess: boolean;
  editSSHKeypair: boolean;
  installNodeExporter: boolean;
  ntpServers: string[];
  ntpSetupType: NTPSetupType;
  providerName: string;
  regions: ConfigureOnPremRegionFormValues[];
  skipProvisioning: boolean;
  sshKeypairName: string;
  sshPort: number | null;
  sshPrivateKeyContent: File;
  sshPrivateKeyContentText: string;
  sshPrivateKeyInputType: SshPrivateKeyInputType;
  sshUser: string;
  version: number;

  nodeExporterPort?: number | null;
  nodeExporterUser?: string;
  ybHomeDir?: string;

  // See CrossCloudFederatedIamFields: one opt-in per storage cloud, never a "direction".
  federationGcsCredentialFile?: File;
  federationGcsEnabled?: boolean;
  federationGcsAudience?: string;
  federationS3Enabled?: boolean;
  federationS3RoleArn?: string;
  federationS3Audience?: string;
}

const VALIDATION_SCHEMA = object().shape({
  ...FEDERATED_IAM_VALIDATION,
  providerName: string()
    .required('Provider Name is required.')
    .matches(
      ACCEPTABLE_CHARS,
      'Provider name cannot contain special characters other than "-", and "_"'
    ),
  sshUser: string().when('skipProvisioning', {
    is: false,
    then: string().required('SSH user is required.')
  }),
  sshPrivateKeyContent: mixed().when(
    ['editSSHKeypair', 'skipProvisioning', 'sshPrivateKeyInputType'],
    {
      is: (editSSHKeypair, skipProvisioning, sshPrivateKeyInputType) =>
        editSSHKeypair &&
        !skipProvisioning &&
        sshPrivateKeyInputType === SshPrivateKeyInputType.UPLOAD_KEY,
      then: mixed().required('SSH private key is required.')
    }
  ),
  sshPrivateKeyContentText: string().when(
    ['editSSHKeypair', 'skipProvisioning', 'sshPrivateKeyInputType'],
    {
      is: (editSSHKeypair, skipProvisioning, sshPrivateKeyInputType) =>
        editSSHKeypair &&
        !skipProvisioning &&
        sshPrivateKeyInputType === SshPrivateKeyInputType.PASTE_KEY,
      then: string().required('SSH private key is required.')
    }
  ),
  ntpServers: array().when('ntpSetupType', {
    is: NTPSetupType.SPECIFIED,
    then: array().of(
      string().matches(
        NTP_SERVER_REGEX,
        (testContext) =>
          `NTP servers must be provided in IPv4, IPv6, or hostname format. '${testContext.originalValue}' is not valid.`
      )
    )
  }),
  regions: array().min(1, 'Provider configurations must contain at least one region.')
});

const FORM_NAME = 'OnPremProviderEditForm';

export const OnPremProviderEditForm = ({
  editProvider,
  linkedUniverses,
  providerConfig
}: OnPremProviderEditFormProps) => {
  const [isRegionFormModalOpen, setIsRegionFormModalOpen] = useState<boolean>(false);
  const [isDeleteRegionModalOpen, setIsDeleteRegionModalOpen] = useState<boolean>(false);
  const [regionSelection, setRegionSelection] = useState<ConfigureOnPremRegionFormValues>();
  const [regionOperation, setRegionOperation] = useState<RegionOperation>(RegionOperation.ADD);
  const { t } = useTranslation();

  const defaultValues = constructDefaultFormValues(providerConfig);
  const formMethods = useForm<OnPremProviderEditFormFieldValues>({
    defaultValues: defaultValues,
    resolver: yupResolver(VALIDATION_SCHEMA)
  });

  const customerUUID = localStorage.getItem('customerId') ?? '';
  const isYnpManagedProvider = providerConfig.details.cloudInfo.onprem.ynpManaged === true;
  const customerRuntimeConfigQuery = useQuery(
    runtimeConfigQueryKey.customerScope(customerUUID),
    () => api.fetchRuntimeConfigs(customerUUID, true)
  );
  const providerRuntimeConfigQuery = useQuery(
    runtimeConfigQueryKey.providerScope(providerConfig.uuid),
    () => api.fetchRuntimeConfigs(providerConfig.uuid, true),
    { enabled: isYnpManagedProvider }
  );
  const { isRuntimeConfigLoading, isValidationEnabled } = useIsProviderValidationEnabled(
    CloudType.onprem
  );

  if (
    customerRuntimeConfigQuery.isLoading ||
    customerRuntimeConfigQuery.isIdle ||
    isRuntimeConfigLoading ||
    (isYnpManagedProvider &&
      (providerRuntimeConfigQuery.isLoading || providerRuntimeConfigQuery.isIdle))
  ) {
    return <YBLoading />;
  }
  if (customerRuntimeConfigQuery.isError) {
    return (
      <YBErrorIndicator
        customErrorMessage={t('failedToFetchCustomerRuntimeConfig', { keyPrefix: 'queryError' })}
      />
    );
  }

  const allowYnpManagedProviderEdit =
    providerRuntimeConfigQuery.data?.configEntries?.some(
      (configEntry: { key: string; value: string }) =>
        configEntry.key === RuntimeConfigKey.ALLOW_YNP_MANAGED_PROVIDER_EDIT &&
        configEntry.value === 'true'
    ) ?? false;
  // A failed read stays locked. The API rejects the edit unless the override is set.
  const isYnpManagedLocked = isYnpManagedProvider && !allowYnpManagedProviderEdit;

  const onFormSubmit = async (
    formValues: OnPremProviderEditFormFieldValues,
    shouldValidate: boolean,
    ignoreValidationErrors = false
  ) => {
    if (isYnpManagedLocked) {
      return;
    }
    if (formValues.ntpSetupType === NTPSetupType.SPECIFIED && !formValues.ntpServers.length) {
      formMethods.setError('ntpServers', {
        type: 'min',
        message: 'Please specify at least one NTP server.'
      });
      return;
    }

    try {
      const providerPayload = await constructProviderPayload(formValues, providerConfig);
      try {
        await editProvider(providerPayload, {
          shouldValidate: shouldValidate,
          ignoreValidationErrors: ignoreValidationErrors
        });
      } catch (_) {
        // Handled with `mutateOptions.onError`
      }
    } catch (error: any) {
      toast.error(error.message ?? error);
    }
  };

  const onFormValidateAndSubmit: SubmitHandler<OnPremProviderEditFormFieldValues> = async (
    formValues
  ) => await onFormSubmit(formValues, isValidationEnabled);

  const onFormReset = () => {
    formMethods.reset(defaultValues);
  };
  const showAddRegionFormModal = () => {
    setRegionSelection(undefined);
    setRegionOperation(RegionOperation.ADD);
    setIsRegionFormModalOpen(true);
  };
  const showEditRegionFormModal = (regionOperation: RegionOperation) => {
    setRegionOperation(regionOperation);
    setIsRegionFormModalOpen(true);
  };
  const hideRegionFormModal = () => {
    setIsRegionFormModalOpen(false);
  };
  const showDeleteRegionModal = () => {
    setIsDeleteRegionModalOpen(true);
  };
  const hideDeleteRegionModal = () => {
    setIsDeleteRegionModalOpen(false);
  };

  const regions = formMethods.watch('regions', defaultValues.regions);
  const setRegions = (regions: ConfigureOnPremRegionFormValues[]) =>
    formMethods.setValue('regions', regions, { shouldValidate: true });
  const onRegionFormSubmit = (currentRegion: ConfigureOnPremRegionFormValues) => {
    regionOperation === RegionOperation.ADD
      ? addItem(currentRegion, regions, setRegions)
      : editItem(currentRegion, regions, setRegions);
  };
  const onDeleteRegionSubmit = (currentRegion: ConfigureOnPremRegionFormValues) =>
    deleteItem(currentRegion, regions, setRegions);

  const installNodeExporter = formMethods.watch(
    'installNodeExporter',
    defaultValues.installNodeExporter
  );
  const currentProviderVersion = formMethods.watch('version', defaultValues.version);
  const editSSHKeypair = formMethods.watch('editSSHKeypair', defaultValues.editSSHKeypair);
  const latestAccessKey = getLatestAccessKey(providerConfig.allAccessKeys);
  // The port defaults to 22 on the backend, so it does not tell us whether SSH is configured.
  const hasSshUser = !!providerConfig.details.sshUser;
  const hasSshConfig = hasSshUser || !!latestAccessKey;
  const existingRegions = providerConfig.regions.map((region) => region.code);
  const runtimeConfigEntries = customerRuntimeConfigQuery.data.configEntries ?? [];
  /**
   * In use zones for selected region.
   */
  const inUseZones = getInUseAzs(providerConfig.uuid, linkedUniverses, regionSelection?.code);
  const isEditInUseProviderEnabled = runtimeConfigEntries.some(
    (config: any) =>
      config.key === RuntimeConfigKey.EDIT_IN_USE_PROVIDER_UI_FEATURE_FLAG &&
      config.value === 'true'
  );
  const isProviderInUse = linkedUniverses.length > 0;
  const isFormDisabled =
    isYnpManagedLocked ||
    (!isEditInUseProviderEnabled && isProviderInUse) ||
    getIsFormDisabled(formMethods.formState, providerConfig) ||
    !hasNecessaryPerm(ApiPermissionMap.MODIFY_PROVIDER);
  return (
    <Box display="flex" justifyContent="center">
      <FormProvider {...formMethods}>
        <FormContainer
          name="OnPremProviderForm"
          onSubmit={formMethods.handleSubmit(onFormValidateAndSubmit)}
        >
          {currentProviderVersion < providerConfig.version && (
            <VersionWarningBanner onReset={onFormReset} dataTestIdPrefix={FORM_NAME} />
          )}
          <Typography variant="h3">
            {isYnpManagedLocked
              ? t('integrations.tab.infrastructure.onPrem.ynpManagedProviderTitle')
              : 'Manage OnPrem Provider Configuration'}
          </Typography>
          {isYnpManagedLocked && (
            <Box marginTop="16px" marginBottom="16px">
              <YBBanner variant={YBBannerVariant.INFO}>
                <Typography variant="body2">
                  {t('integrations.tab.infrastructure.onPrem.ynpManagedProviderInfoBanner')}
                </Typography>
              </YBBanner>
            </Box>
          )}
          <FormField providerNameField={true}>
            <FieldLabel>Provider Name</FieldLabel>
            <YBInputField
              control={formMethods.control}
              name="providerName"
              fullWidth
              disabled={getIsFieldDisabled(
                ProviderCode.KUBERNETES,
                'providerName',
                isFormDisabled,
                isProviderInUse
              )}
            />
          </FormField>
          <Box width="100%" display="flex" flexDirection="column" gridGap="32px">
            <FieldGroup
              heading="Regions"
              headerAccessories={
                regions.length > 0 ? (
                  <RbacValidator accessRequiredOn={ApiPermissionMap.MODIFY_PROVIDER} isControl>
                    <YBButton
                      btnIcon="fa fa-plus"
                      btnText="Add Region"
                      btnClass="btn btn-default"
                      btnType="button"
                      onClick={showAddRegionFormModal}
                      disabled={getIsFieldDisabled(
                        ProviderCode.KUBERNETES,
                        'regions',
                        isFormDisabled,
                        isProviderInUse
                      )}
                      data-testid={`${FORM_NAME}-AddRegionButton`}
                    />
                  </RbacValidator>
                ) : null
              }
            >
              <RegionList
                providerCode={ProviderCode.ON_PREM}
                providerOperation={ProviderOperation.EDIT}
                providerUuid={providerConfig.uuid}
                regions={regions}
                existingRegions={existingRegions}
                setRegionSelection={setRegionSelection}
                showAddRegionFormModal={showAddRegionFormModal}
                showEditRegionFormModal={showEditRegionFormModal}
                showDeleteRegionModal={showDeleteRegionModal}
                isDisabled={getIsFieldDisabled(
                  ProviderCode.KUBERNETES,
                  'regions',
                  isFormDisabled,
                  isProviderInUse
                )}
                isError={!!formMethods.formState.errors.regions}
                linkedUniverses={linkedUniverses}
                isEditInUseProviderEnabled={isEditInUseProviderEnabled}
              />
              {formMethods.formState.errors.regions?.message ? (
                <FormHelperText error={true}>
                  {formMethods.formState.errors.regions?.message}
                </FormHelperText>
              ) : null}
            </FieldGroup>
            {(!isYnpManagedLocked || hasSshConfig) && (
              <FieldGroup heading="SSH Key Pairs">
                {(!isYnpManagedLocked || hasSshUser) && (
                  <FormField>
                    <FieldLabel>SSH User</FieldLabel>
                    <YBInputField
                      control={formMethods.control}
                      name="sshUser"
                      disabled={getIsFieldDisabled(
                        ProviderCode.KUBERNETES,
                        'sshUser',
                        isFormDisabled,
                        isProviderInUse
                      )}
                      fullWidth
                    />
                  </FormField>
                )}
                <FormField>
                  <FieldLabel>SSH Port</FieldLabel>
                  <YBInputField
                    control={formMethods.control}
                    name="sshPort"
                    type="number"
                    inputProps={{ min: 1, max: 65535 }}
                    disabled={getIsFieldDisabled(
                      ProviderCode.KUBERNETES,
                      'sshPort',
                      isFormDisabled,
                      isProviderInUse
                    )}
                    fullWidth
                  />
                </FormField>
                {(!isYnpManagedLocked || !!latestAccessKey) && (
                  <>
                    <FormField>
                      <FieldLabel>Current SSH Keypair Name</FieldLabel>
                      <YBInput
                        value={latestAccessKey?.keyInfo?.keyPairName}
                        disabled={true}
                        fullWidth
                      />
                    </FormField>
                    <FormField>
                      <FieldLabel>Current SSH Private Key</FieldLabel>
                      <YBInput
                        value={latestAccessKey?.keyInfo?.privateKey}
                        disabled={true}
                        fullWidth
                      />
                    </FormField>
                  </>
                )}
                {!isYnpManagedLocked && (
                  <>
                    <FormField>
                      <FieldLabel>Change SSH Keypair</FieldLabel>
                      <YBToggleField
                        name="editSSHKeypair"
                        control={formMethods.control}
                        disabled={getIsFieldDisabled(
                          ProviderCode.KUBERNETES,
                          'editSSHKeypair',
                          isFormDisabled,
                          isProviderInUse
                        )}
                      />
                    </FormField>
                    {editSSHKeypair && (
                      <>
                        <FormField>
                          <FieldLabel>SSH Keypair Name</FieldLabel>
                          <YBInputField
                            control={formMethods.control}
                            name="sshKeypairName"
                            disabled={getIsFieldDisabled(
                              ProviderCode.KUBERNETES,
                              'sshKeypairName',
                              isFormDisabled,
                              isProviderInUse
                            )}
                            fullWidth
                          />
                        </FormField>
                        <SshPrivateKeyFormField
                          isFormDisabled={isFormDisabled}
                          isProviderInUse={isProviderInUse}
                          providerCode={ProviderCode.ON_PREM}
                        />
                      </>
                    )}
                  </>
                )}
              </FieldGroup>
            )}
            <FieldGroup heading="Advanced">
              <FormField>
                <FieldLabel
                  infoTitle="DB Nodes have public internet access?"
                  infoContent="If yes, YBA will install some software packages on the DB nodes by downloading from the public internet. If not, all installation of software on the nodes will download from only this YBA instance."
                >
                  DB Nodes have public internet access?
                </FieldLabel>
                <YBToggleField
                  name="dbNodePublicInternetAccess"
                  control={formMethods.control}
                  disabled={getIsFieldDisabled(
                    ProviderCode.KUBERNETES,
                    'dbNodePublicInternetAccess',
                    isFormDisabled,
                    isProviderInUse
                  )}
                />
              </FormField>
              <FormField>
                <FieldLabel
                  infoTitle="Manually Provision Nodes"
                  infoContent="If enabled, node provisioning will not be done when the universe is created. A pre-provision script will be provided to be run manually instead."
                >
                  Manually Provision Nodes
                </FieldLabel>
                <YBToggleField
                  name="skipProvisioning"
                  control={formMethods.control}
                  disabled={getIsFieldDisabled(
                    ProviderCode.KUBERNETES,
                    'skipProvisioning',
                    isFormDisabled,
                    isProviderInUse
                  )}
                />
              </FormField>
              <FormField>
                <FieldLabel>YB Nodes Home Directory (Optional)</FieldLabel>
                <YBInputField
                  control={formMethods.control}
                  name="ybHomeDir"
                  fullWidth
                  disabled={getIsFieldDisabled(
                    ProviderCode.KUBERNETES,
                    'ybHomeDir',
                    isFormDisabled,
                    isProviderInUse
                  )}
                />
              </FormField>
              <FormField>
                <FieldLabel>Install Node Exporter</FieldLabel>
                <YBToggleField
                  name="installNodeExporter"
                  control={formMethods.control}
                  disabled={getIsFieldDisabled(
                    ProviderCode.KUBERNETES,
                    'installNodeExporter',
                    isFormDisabled,
                    isProviderInUse
                  )}
                />
              </FormField>
              {installNodeExporter && (
                <FormField>
                  <FieldLabel>Node Exporter User</FieldLabel>
                  <YBInputField
                    control={formMethods.control}
                    name="nodeExporterUser"
                    fullWidth
                    disabled={getIsFieldDisabled(
                      ProviderCode.KUBERNETES,
                      'nodeExporterUser',
                      isFormDisabled,
                      isProviderInUse
                    )}
                  />
                </FormField>
              )}
              <FormField>
                <FieldLabel>Node Exporter Port</FieldLabel>
                <YBInputField
                  control={formMethods.control}
                  name="nodeExporterPort"
                  type="number"
                  fullWidth
                  disabled={getIsFieldDisabled(
                    ProviderCode.KUBERNETES,
                    'nodeExporterPort',
                    isFormDisabled,
                    isProviderInUse
                  )}
                />
              </FormField>
              <FormField>
                <FieldLabel>NTP Setup</FieldLabel>
                <NTPConfigField
                  isDisabled={getIsFieldDisabled(
                    ProviderCode.KUBERNETES,
                    'ntpServers',
                    isFormDisabled,
                    isProviderInUse
                  )}
                  providerCode={ProviderCode.ON_PREM}
                />
              </FormField>
            </FieldGroup>
            <CrossCloudFederatedIamFields
              control={formMethods.control}
              isFormDisabled={isFormDisabled}
            />
            {(formMethods.formState.isValidating || formMethods.formState.isSubmitting) && (
              <Box display="flex" gridGap="5px" marginLeft="auto">
                <CircularProgress size={16} color="primary" thickness={5} />
              </Box>
            )}
          </Box>
          {!isYnpManagedLocked && (
            <Box marginTop="16px">
              <RbacValidator
                accessRequiredOn={ApiPermissionMap.MODIFY_PROVIDER}
                isControl
                overrideStyle={{ float: 'right' }}
              >
                <YBButton
                  btnText={isValidationEnabled ? 'Validate and Apply Changes' : 'Apply Changes'}
                  btnClass="btn btn-default save-btn"
                  btnType="submit"
                  disabled={isFormDisabled || formMethods.formState.isValidating}
                  data-testid={`${FORM_NAME}-SubmitButton`}
                />
              </RbacValidator>
              <YBButton
                btnText="Clear Changes"
                btnClass="btn btn-default"
                onClick={(e: any) => {
                  onFormReset();
                  e.currentTarget.blur();
                }}
                disabled={isFormDisabled}
                data-testid={`${FORM_NAME}-ClearButton`}
              />
            </Box>
          )}
        </FormContainer>
      </FormProvider>
      {isRegionFormModalOpen && (
        <ConfigureOnPremRegionModal
          configuredRegions={regions}
          isProviderFormDisabled={isFormDisabled}
          inUseZones={inUseZones}
          onClose={hideRegionFormModal}
          onRegionSubmit={onRegionFormSubmit}
          open={isRegionFormModalOpen}
          regionSelection={regionSelection}
          regionOperation={regionOperation}
        />
      )}
      {isDeleteRegionModalOpen && (
        <DeleteRegionModal
          region={regionSelection}
          onClose={hideDeleteRegionModal}
          open={isDeleteRegionModalOpen}
          deleteRegion={onDeleteRegionSubmit}
        />
      )}
    </Box>
  );
};

const constructDefaultFormValues = (
  providerConfig: OnPremProvider
): Partial<OnPremProviderEditFormFieldValues> => ({
  dbNodePublicInternetAccess: !providerConfig.details.airGapInstall,
  editSSHKeypair: false,
  installNodeExporter: !!providerConfig.details.installNodeExporter,
  nodeExporterPort: providerConfig.details.nodeExporterPort ?? null,
  nodeExporterUser: providerConfig.details.nodeExporterUser ?? '',
  ntpServers: providerConfig.details.ntpServers,
  ntpSetupType: getNtpSetupType(providerConfig),
  providerName: providerConfig.name,
  regions: providerConfig.regions.map((region) => ({
    fieldId: generateLowerCaseAlphanumericId(),
    code: region.code,
    name: region.name || region.code,
    location: getOnPremLocationOption(region.latitude, region.longitude),
    latitude: region.latitude,
    longitude: region.longitude,
    zones: region.zones.map((zone) => ({
      code: zone.code
    }))
  })),
  skipProvisioning: providerConfig.details.skipProvisioning,
  sshPrivateKeyInputType: SshPrivateKeyInputType.UPLOAD_KEY,
  sshPort: providerConfig.details.sshPort ?? null,
  sshUser: providerConfig.details.sshUser ?? '',
  version: providerConfig.version,
  ybHomeDir: providerConfig.details.cloudInfo.onprem.ybHomeDir ?? '',
  ...federationFormValuesFromProvider(providerConfig.details.cloudInfo.onprem)
});

const constructProviderPayload = async (
  formValues: OnPremProviderEditFormFieldValues,
  providerConfig: OnPremProvider
): Promise<YBProviderMutation> => {
  let sshPrivateKeyContent = '';
  if (formValues.sshPrivateKeyInputType === SshPrivateKeyInputType.UPLOAD_KEY) {
    try {
      sshPrivateKeyContent = formValues.sshPrivateKeyContent
        ? ((await readFileAsText(formValues.sshPrivateKeyContent)) ?? '')
        : '';
    } catch (error) {
      throw new Error(`An error occurred while processing the SSH private key file: ${error}`);
    }
  } else {
    sshPrivateKeyContent = formValues.sshPrivateKeyContentText;
  }

  const allAccessKeysPayload = constructAccessKeysEditPayload(
    formValues.editSSHKeypair,
    KeyPairManagement.SELF_MANAGED,
    { sshKeypairName: formValues.sshKeypairName, sshPrivateKeyContent: sshPrivateKeyContent },
    providerConfig.allAccessKeys
  );

  const {
    airGapInstall,
    cloudInfo,
    installNodeExporter,
    ntpServers,
    passwordlessSudoAccess,
    provisionInstanceScript,
    setUpChrony,
    skipProvisioning,
    sshPort,
    sshUser,
    ...unexposedProviderDetailFields
  } = providerConfig.details;
  // Federation fields are pulled out of the passthrough because the form owns them now. The
  // deprecated flat federatedIamAudience is dropped here and re-emitted as a gcp target by
  // buildFederationTargets, which migrates a pre-existing provider on its first edit.
  const {
    ybHomeDir,
    enableFederatedIam,
    crossCloudFederationTargets,
    federatedIamAudience,
    ...unexposedProviderCloudInfoFields
  } = cloudInfo.onprem as any;
  return {
    code: ProviderCode.ON_PREM,
    name: formValues.providerName,
    ...allAccessKeysPayload,
    details: {
      ...unexposedProviderDetailFields,
      airGapInstall: !formValues.dbNodePublicInternetAccess,
      cloudInfo: {
        [ProviderCode.ON_PREM]: {
          ...unexposedProviderCloudInfoFields,
          ...(formValues.ybHomeDir && { ybHomeDir: formValues.ybHomeDir }),
          ...buildFederationPayload(formValues)
        }
      },
      installNodeExporter: formValues.installNodeExporter,
      ...(formValues.nodeExporterPort && { nodeExporterPort: formValues.nodeExporterPort }),
      ...(formValues.nodeExporterUser && { nodeExporterUser: formValues.nodeExporterUser }),
      ntpServers: formValues.ntpServers,
      passwordlessSudoAccess: providerConfig.details.passwordlessSudoAccess,
      provisionInstanceScript: providerConfig.details.provisionInstanceScript,
      setUpChrony: formValues.ntpSetupType !== NTPSetupType.NO_NTP,
      skipProvisioning: formValues.skipProvisioning,
      ...(formValues.sshPort && { sshPort: formValues.sshPort }),
      ...(formValues.sshUser && { sshUser: formValues.sshUser })
    },
    regions: [
      ...formValues.regions.map<OnPremRegionMutation>((regionFormValues) => {
        const existingRegion = findExistingRegion<OnPremProvider, OnPremRegion>(
          providerConfig,
          regionFormValues.code
        );
        return {
          ...existingRegion,
          latitude: regionFormValues.latitude,
          longitude: regionFormValues.longitude,
          code: regionFormValues.code,
          name: regionFormValues.name,
          zones: [
            ...regionFormValues.zones.map((azFormValues) => {
              const existingZone = findExistingZone<OnPremRegion, OnPremAvailabilityZone>(
                existingRegion,
                azFormValues.code
              );
              return {
                ...(existingZone
                  ? {
                      ...existingZone
                    }
                  : { active: true }),
                code: azFormValues.code,
                name: azFormValues.code
              };
            }),
            ...getDeletedZones(existingRegion?.zones, regionFormValues.zones)
          ] as OnPremAvailabilityZoneMutation[]
        };
      }),
      ...getDeletedRegions(providerConfig.regions, formValues.regions)
    ] as OnPremRegionMutation[],
    version: formValues.version
  };
};
