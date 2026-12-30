// Copyright (c) YugabyteDB, Inc.

import React, { Component, Fragment } from 'react';
import { Row, Col, OverlayTrigger, Tooltip } from 'react-bootstrap';
import { Field, Formik } from 'formik';
import { toast } from 'react-toastify';
import {
  YBFormInput,
  YBButton,
  YBFormSelect,
  YBCheckBox,
  YBFormDropZone,
  YBFormToggle
} from '../../common/forms/fields';
import { YBLoadingCircleIcon } from '../../common/indicators';
import { getPromiseState } from '../../../utils/PromiseUtils';
import { ListKeyManagementConfigurations } from './ListKeyManagementConfigurations';
import * as Yup from 'yup';

import {
  AWS_REGIONS,
  GCP_KMS_REGIONS,
  GCP_KMS_REGIONS_FLATTENED,
  OCI_KMS_Region
} from '../PublicCloud/views/providerRegionsData';
import { readUploadedFile } from '../../../utils/UniverseUtils';
import { change } from 'redux-form';
import YBInfoTip from '../../common/descriptors/YBInfoTip';
import { isRbacEnabled } from '../../../redesign/features/rbac/common/RbacUtils';
import { getYBAHost } from '../../configRedesign/providerRedesign/utils';
import { RuntimeConfigKey, YBAHost } from '../../../redesign/helpers/constants';

import './KeyManagementConfiguration.scss';

const awsRegionList = AWS_REGIONS.map((region, index) => {
  return {
    value: region.destVpcRegion,
    label: region.destVpcRegion
  };
});

export const KmsProvider = {
  AWS: 'AWS',
  HASHICORP: 'HASHICORP',
  GCP: 'GCP',
  AZU: 'AZU',
  CIPHERTRUST: 'CIPHERTRUST',
  OCI: 'OCI'
};

// TODO: (Daniel) - Replace this hard-coding with an API that returns a list of supported KMS Configurations
const allKmsConfigTypes = [
  // Equinix KMS support is deprecated from 2.12.1
  // { value: 'SMARTKEY', label: 'Equinix SmartKey' },
  { value: KmsProvider.AWS, label: 'AWS KMS' },
  { value: KmsProvider.HASHICORP, label: 'Hashicorp Vault' },
  { value: KmsProvider.GCP, label: 'GCP KMS' },
  { value: KmsProvider.AZU, label: 'Azure KMS' },
  { value: KmsProvider.CIPHERTRUST, label: 'CipherTrust KMS' },
  { value: KmsProvider.OCI, label: 'OCI KMS' }
];

//GCP KMS
export const PROTECTION_LEVELS = [
  { label: 'HSM (Hardware)', value: 'HSM' },
  { label: 'Software', value: 'SOFTWARE' }
];

const DEFAULT_GCP_LOCATION = GCP_KMS_REGIONS[0].options[0];
const DEFAULT_PROTECTION = PROTECTION_LEVELS[0];

// The list API returns these fields masked. Edit mode starts them empty, so a new value is not
// added to the mask; onEditSubmit sends only the fields the user filled in. A field is optional
// in edit mode only if the stored config has a value for it (see hasStoredSecret).
const EDIT_MODE_SECRET_FIELDS = [
  'api_key',
  'AWS_SECRET_ACCESS_KEY',
  'HC_VAULT_TOKEN',
  'HC_VAULT_SECRET_ID',
  'CLIENT_SECRET'
];
const KEEP_SECRET_PLACEHOLDER = 'Leave blank to keep the current value';

//Azu KMS
const AZU_PROTECTION_ALGOS = [{ label: 'RSA', value: 'RSA' }];
const KEY_SIZES = [
  { label: '2048', value: 2048 },
  { label: '3072', value: 3072 },
  { label: '4096', value: 4096 }
];
const DEFAULT_AZU_PROTECTION_ALGO = AZU_PROTECTION_ALGOS[0];
const DEFAULT_KEY_SIZE = KEY_SIZES[0];

// CipherTrust KMS
export const CipherTrustAuthType = {
  PASSWORD: 'PASSWORD',
  REFRESH_TOKEN: 'REFRESH_TOKEN'
};
const CIPHERTRUST_AUTH_OPTIONS = [
  { value: CipherTrustAuthType.PASSWORD, label: 'User Credentials' },
  { value: CipherTrustAuthType.REFRESH_TOKEN, label: 'Refresh Token' }
];
const DEFAULT_CIPHERTRUST_AUTH_OPTION = CIPHERTRUST_AUTH_OPTIONS[0];

const CipherTrustKeyAlgorithm = {
  AES: 'AES'
};

const CIPHERTRUST_KEY_SIZE_OPTIONS = {
  [CipherTrustKeyAlgorithm.AES]: {
    default: { label: '256', value: 256 },
    options: [
      { label: '128', value: 128 },
      { label: '192', value: 192 },
      { label: '256', value: 256 }
    ]
  }
};

const CIPHERTRUST_KEY_ALGORITHM_OPTIONS = Object.keys(CIPHERTRUST_KEY_SIZE_OPTIONS).map(
  (keyAlgo) => ({
    label: keyAlgo,
    value: keyAlgo
  })
);
const DEFAULT_CIPHERTRUST_KEY_ALGORITHM_OPTION = CIPHERTRUST_KEY_ALGORITHM_OPTIONS[0];

// OCI KMS
export const OciKmsAuthType = {
  API_KEY: 'API_KEY',
  INSTANCE_PRINCIPAL: 'INSTANCE_PRINCIPAL'
  // RESOURCE_PRINCIPAL: 'RESOURCE_PRINCIPAL'
};
const OCI_AUTH_OPTIONS = [
  { value: OciKmsAuthType.API_KEY, label: 'API Key' },
  { value: OciKmsAuthType.INSTANCE_PRINCIPAL, label: 'Instance Principal' }
];
const DEFAULT_OCI_AUTH_OPTION = OCI_AUTH_OPTIONS[0];

//Form Data
const DEFAULT_FORM_DATA = {
  kmsProvider: { value: KmsProvider.AWS, label: 'AWS KMS' },
  PROTECTION_LEVEL: DEFAULT_PROTECTION,
  LOCATION_ID: DEFAULT_GCP_LOCATION,
  AZU_KEY_ALGORITHM: DEFAULT_AZU_PROTECTION_ALGO,
  AZU_KEY_SIZE: DEFAULT_KEY_SIZE,
  ociAuthType: DEFAULT_OCI_AUTH_OPTION,
  editOciPrivateKey: false,
  ciphertrustAuthType: DEFAULT_CIPHERTRUST_AUTH_OPTION,
  cipherTrustKeyAlgorithm: DEFAULT_CIPHERTRUST_KEY_ALGORITHM_OPTION,
  cipherTrustKeySize:
    CIPHERTRUST_KEY_SIZE_OPTIONS[DEFAULT_CIPHERTRUST_KEY_ALGORITHM_OPTION?.value]?.default
};

//HCP KMS
const HcpAuthType = {
  Token: 'TOKEN',
  AppRole: 'APPROLE'
};

export const HCP_AUTHENTICATION_TYPE = [
  { label: 'Token', value: HcpAuthType.Token },
  { label: 'AppRole', value: HcpAuthType.AppRole }
];

const DEFAULT_HCP_AUTHENTICATION_TYPE = HCP_AUTHENTICATION_TYPE[0];

class KeyManagementConfiguration extends Component {
  state = {
    listView: false,
    enabledIAMProfile: false,
    enabledMI: false,
    hcpAuthType: DEFAULT_HCP_AUTHENTICATION_TYPE,
    useCmkPolicy: false,
    mode: 'NEW',
    formData: DEFAULT_FORM_DATA,
    storedSecretFields: []
  };

  isEditMode = () => {
    const { mode } = this.state;
    return mode === 'EDIT';
  };

  hasStoredSecret = (field) => {
    return this.isEditMode() && this.state.storedSecretFields.includes(field);
  };

  isTokenMode = () => {
    const { hcpAuthType } = this.state;
    return hcpAuthType.value === HcpAuthType.Token;
  };

  isAppRoleMode = () => {
    const { hcpAuthType } = this.state;
    return hcpAuthType.value === HcpAuthType.AppRole;
  };

  updateFormField = (field, value) => {
    this.props.dispatch(change('kmsProviderConfigForm', field, value));
  };

  componentDidMount() {
    this.props.fetchKMSConfigList().then((response) => {
      if (isRbacEnabled() || response.payload?.data?.length) {
        this.setState({ listView: true });
      }
    });
    this.props.fetchHostInfo();
    this.props.fetchCustomerRuntimeConfigs();
    this._ismounted = true;
  }

  componentWillUnmount() {
    this._ismounted = false;
  }

  //recursively monitor task status
  onTaskFailure = (mode) => {
    const message = `Failed to ${mode === 'EDIT' ? 'update' : 'add'} configuration`;
    toast.error(message, { autoClose: 2500 });
  };

  onTaskSuccess = (mode) => {
    const message = `Successfully ${mode === 'EDIT' ? 'updated' : 'added'} the configuration`;
    toast.success(message, { autoClose: 2500 });
    this.props.fetchKMSConfigList();
  };

  monitorTaskStatus = (taskUUID, mode) => {
    this._ismounted &&
      this.props.getCurrentTaskData(taskUUID).then((res) => {
        if (res.error) this.onTaskFailure(mode);
        else {
          const status = res.payload?.data?.status;
          if (status === 'Failure') this.onTaskFailure(mode);
          else if (status === 'Success') this.onTaskSuccess(mode);
          else setTimeout(() => this.monitorTaskStatus(taskUUID, mode), 5000); //recursively check task status
        }
      });
  };

  onEditSubmit = (values) => {
    const { updateKMSConfig } = this.props;
    const { mode, formData } = this.state;
    const { kmsProvider } = values;

    if (kmsProvider) {
      const data = {};

      const isFieldModified = (fieldname) => {
        return values[fieldname] && formData[fieldname] !== values[fieldname];
      };

      const updateConfig = (data) => {
        updateKMSConfig(values.configUUID, data).then((res) => {
          if (res) {
            this.setState(
              {
                listView: true,
                mode: 'NEW',
                hcpAuthType: DEFAULT_HCP_AUTHENTICATION_TYPE,
                formData: DEFAULT_FORM_DATA
              },
              () => {
                this.monitorTaskStatus(res.payload.data.taskUUID, mode);
              }
            );
          }
        });
      };

      switch (kmsProvider.value) {
        case KmsProvider.OCI: {
          if (isFieldModified('TENANCY_OCID')) data['ociTenancyId'] = values.TENANCY_OCID;
          if (isFieldModified('USER_OCID')) data['ociUserId'] = values.USER_OCID;
          if (isFieldModified('FINGERPRINT')) data['ociFingerprint'] = values.FINGERPRINT;
          if (isFieldModified('OCI_COMPARTMENT_OCID')) {
            data['ociCompartmentId'] = values.OCI_COMPARTMENT_OCID;
          }

          if (values.editOciPrivateKey && values.PRIVATE_KEY) {
            readUploadedFile(values.PRIVATE_KEY).then((privateKeyContent) => {
              data['ociPrivateKeyContent'] = privateKeyContent;
              updateConfig(data);
            });
            return;
          }
          break;
        }
        case KmsProvider.AWS:
          if (values.AWS_KMS_ENDPOINT) data['AWS_KMS_ENDPOINT'] = values.AWS_KMS_ENDPOINT;

          if (!this.state.enabledIAMProfile) {
            if (isFieldModified('AWS_ACCESS_KEY_ID'))
              data['AWS_ACCESS_KEY_ID'] = values.AWS_ACCESS_KEY_ID;
            if (isFieldModified('AWS_SECRET_ACCESS_KEY'))
              data['AWS_SECRET_ACCESS_KEY'] = values.AWS_SECRET_ACCESS_KEY;
          }

          if (values.cmkPolicyContent) {
            readUploadedFile(values.cmkPolicyContent).then((text) => {
              data['cmk_policy'] = text;
              updateConfig(data);
            });
            return;
          } else if (values.cmk_id) {
            data['cmk_id'] = values.cmk_id;
          }
          break;
        case KmsProvider.HASHICORP:
          data['HC_VAULT_ADDRESS'] = values.HC_VAULT_ADDRESS;
          if (this.isTokenMode()) {
            if (isFieldModified('HC_VAULT_TOKEN')) data['HC_VAULT_TOKEN'] = values.HC_VAULT_TOKEN;
          } else if (this.isAppRoleMode()) {
            if (isFieldModified('HC_VAULT_ROLE_ID')) {
              data['HC_VAULT_ROLE_ID'] = values.HC_VAULT_ROLE_ID;
            }
            if (isFieldModified('HC_VAULT_SECRET_ID')) {
              data['HC_VAULT_SECRET_ID'] = values.HC_VAULT_SECRET_ID;
            }
            if (isFieldModified('HC_VAULT_AUTH_NAMESPACE')) {
              data['HC_VAULT_AUTH_NAMESPACE'] = values.HC_VAULT_AUTH_NAMESPACE;
            }
          }
          break;
        default:
        case 'SMARTKEY':
          data['base_url'] = values.base_url || 'api.amer.smartkey.io';
          if (isFieldModified('api_key')) data['api_key'] = values.api_key;
          break;
        case KmsProvider.GCP:
          if (values.GCP_CONFIG) {
            readUploadedFile(values.GCP_CONFIG).then((creds) => {
              try {
                data['GCP_CONFIG'] = { ...JSON.parse(creds) };
                updateConfig(data);
              } catch (e) {
                toast.error('Invalid Config File', { autoClose: 2500 });
              }
            });

            return;
          }
          break;
        case KmsProvider.AZU:
          if (isFieldModified('CLIENT_ID')) data['CLIENT_ID'] = values.CLIENT_ID;

          if (!this.state.enabledMI) {
            if (isFieldModified('CLIENT_SECRET')) data['CLIENT_SECRET'] = values.CLIENT_SECRET;
          }

          if (isFieldModified('TENANT_ID')) data['TENANT_ID'] = values.TENANT_ID;

          break;

        case KmsProvider.CIPHERTRUST: {
          const ciphertrustAuthType = values.ciphertrustAuthType.value;
          data['AUTH_TYPE'] = ciphertrustAuthType;
          if (ciphertrustAuthType === CipherTrustAuthType.PASSWORD) {
            data['USERNAME'] = values.cipherTrustAuthUsername;
            data['PASSWORD'] = values.cipherTrustAuthPassword;
          } else if (ciphertrustAuthType === CipherTrustAuthType.REFRESH_TOKEN) {
            data['REFRESH_TOKEN'] = values.cipherTrustAuthRefreshToken;
          }
        }
      }
      updateConfig(data);
    }
  };

  onSubmit = (values) => {
    const { setKMSConfig } = this.props;
    const { mode } = this.state;
    const { kmsProvider, name } = values;

    if (kmsProvider) {
      const data = { name };

      const createConfig = (data) => {
        setKMSConfig(kmsProvider.value, data).then((res) => {
          if (res) {
            this.setState({ listView: true, hcpAuthType: DEFAULT_HCP_AUTHENTICATION_TYPE }, () => {
              this.monitorTaskStatus(res.payload.data.taskUUID, mode);
            });
          }
        });
      };

      switch (kmsProvider.value) {
        case KmsProvider.OCI: {
          const ociAuthType = values.ociAuthType?.value ?? OciKmsAuthType.API_KEY;
          data['ociAuthType'] = ociAuthType;
          data['ociRegion'] = values.OCI_REGION.value;
          data['ociCompartmentId'] = values.OCI_COMPARTMENT_OCID;
          data['ociVaultId'] = values.OCI_VAULT_OCID;
          data['ociKeyName'] = values.OCI_KEY_NAME;

          if (ociAuthType === OciKmsAuthType.API_KEY) {
            data['ociTenancyId'] = values.TENANCY_OCID;
            data['ociUserId'] = values.USER_OCID;
            data['ociFingerprint'] = values.FINGERPRINT;
            readUploadedFile(values.PRIVATE_KEY).then((privateKeyContent) => {
              data['ociPrivateKeyContent'] = privateKeyContent;
              createConfig(data);
            });
            return;
          }
          break;
        }
        case KmsProvider.AWS:
          if (values.AWS_KMS_ENDPOINT) data['AWS_KMS_ENDPOINT'] = values.AWS_KMS_ENDPOINT;

          if (!this.state.enabledIAMProfile) {
            data['AWS_ACCESS_KEY_ID'] = values.AWS_ACCESS_KEY_ID;
            data['AWS_SECRET_ACCESS_KEY'] = values.AWS_SECRET_ACCESS_KEY;
          }
          data['AWS_REGION'] = values.region.value;

          if (values.cmkPolicyContent) {
            readUploadedFile(values.cmkPolicyContent).then((text) => {
              data['cmk_policy'] = text;
              createConfig(data);
            });
            return;
          } else if (values.cmk_id) {
            data['cmk_id'] = values.cmk_id;
          }
          break;
        case KmsProvider.HASHICORP:
          data['HC_VAULT_ADDRESS'] = values.HC_VAULT_ADDRESS;
          if (this.isTokenMode()) {
            data['HC_VAULT_TOKEN'] = values.HC_VAULT_TOKEN;
          } else if (this.isAppRoleMode()) {
            data['HC_VAULT_ROLE_ID'] = values.HC_VAULT_ROLE_ID;
            data['HC_VAULT_SECRET_ID'] = values.HC_VAULT_SECRET_ID;
            data['HC_VAULT_AUTH_NAMESPACE'] = values.HC_VAULT_AUTH_NAMESPACE;
          }
          data['HC_VAULT_KEY_NAME'] = values.HC_VAULT_KEY_NAME
            ? values.HC_VAULT_KEY_NAME
            : 'key_yugabyte';
          data['HC_VAULT_MOUNT_PATH'] = values.HC_VAULT_MOUNT_PATH
            ? values.HC_VAULT_MOUNT_PATH
            : 'transit/';
          data['HC_VAULT_ENGINE'] = 'transit';
          break;
        default:
        case 'SMARTKEY':
          data['base_url'] = values.base_url || 'api.amer.smartkey.io';
          data['api_key'] = values.api_key;
          break;
        case KmsProvider.GCP:
          if (values.GCP_CONFIG) {
            readUploadedFile(values.GCP_CONFIG).then((creds) => {
              try {
                data['GCP_CONFIG'] = { ...JSON.parse(creds) };
                data['LOCATION_ID'] = values.LOCATION_ID.value;
                data['PROTECTION_LEVEL'] = values.PROTECTION_LEVEL.value;
                data['KEY_RING_ID'] = values.KEY_RING_ID;
                data['CRYPTO_KEY_ID'] = values.CRYPTO_KEY_ID;

                if (values.GCP_KMS_ENDPOINT) data['GCP_KMS_ENDPOINT'] = values.GCP_KMS_ENDPOINT;

                createConfig(data);
              } catch (e) {
                toast.error('Invalid Config File', { autoClose: 2500 });
              }
            });
            return;
          }

          break;
        case KmsProvider.AZU:
          data['CLIENT_ID'] = values.CLIENT_ID;
          if (!this.state.enabledMI) {
            data['CLIENT_SECRET'] = values.CLIENT_SECRET;
          }
          data['TENANT_ID'] = values.TENANT_ID;
          data['AZU_VAULT_URL'] = values.AZU_VAULT_URL;
          data['AZU_KEY_NAME'] = values.AZU_KEY_NAME;
          data['AZU_KEY_ALGORITHM'] = values.AZU_KEY_ALGORITHM.value;
          data['AZU_KEY_SIZE'] = Number(values.AZU_KEY_SIZE.value);

          break;
        case KmsProvider.CIPHERTRUST: {
          const ciphertrustAuthType = values.ciphertrustAuthType.value;

          data['CIPHERTRUST_MANAGER_URL'] = values.cipherTrustManagerUrl;
          data['AUTH_TYPE'] = ciphertrustAuthType;
          data['KEY_NAME'] = values.cipherTrustKeyName;
          data['KEY_ALGORITHM'] = values.cipherTrustKeyAlgorithm;
          data['KEY_SIZE'] = values.cipherTrustKeySize;

          if (ciphertrustAuthType === CipherTrustAuthType.PASSWORD) {
            data['USERNAME'] = values.cipherTrustAuthUsername;
            data['PASSWORD'] = values.cipherTrustAuthPassword;
          } else if (ciphertrustAuthType === CipherTrustAuthType.REFRESH_TOKEN) {
            data['REFRESH_TOKEN'] = values.cipherTrustAuthRefreshToken;
          }
        }
      }

      createConfig(data);
    }
  };

  getSmartKeyForm = () => {
    return (
      <Fragment>
        <Row className="config-provider-row" key={'url-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">API Url</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'base_url'}
              component={YBFormInput}
              placeholder={'api.amer.smartkey.io'}
              className={'kube-provider-input-field'}
            />
          </Col>
        </Row>
        <Row className="config-provider-row" key={'private-key-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Secret API Key</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'api_key'}
              component={YBFormInput}
              type="password"
              autoComplete="new-password"
              placeholder={this.hasStoredSecret('api_key') ? KEEP_SECRET_PLACEHOLDER : ''}
              className={'kube-provider-input-field'}
            />
          </Col>
        </Row>
      </Fragment>
    );
  };

  getAWSForm = (values) => {
    const { hostInfo } = this.props;
    const isEdit = this.isEditMode();
    return (
      <Fragment>
        <Row className="config-provider-row" key={'iam-enable-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Use IAM Profile</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'enableIAMProfile'}
              component={YBCheckBox}
              disabled={hostInfo === undefined || getYBAHost(hostInfo) !== YBAHost.AWS}
              checkState={this.state.enabledIAMProfile ? true : false}
              input={{
                onChange: () => this.setState({ enabledIAMProfile: !this.state.enabledIAMProfile })
              }}
              className={'kube-provider-input-field'}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Use IAM Profile"
              content="Select to use an IAM profile attached to an EC2 instance running the platform."
            />
          </Col>
        </Row>
        <Row className="config-provider-row" key={'access-key-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Access Key Id</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'AWS_ACCESS_KEY_ID'}
              component={YBFormInput}
              disabled={this.state.enabledIAMProfile}
              className={'kube-provider-input-field'}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip title="Access Key Id" content="Enter your AWS access key ID." />
          </Col>
        </Row>
        <Row className="config-provider-row" key={'secret-key-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Secret Key Id</div>
          </Col>
          <Col lg={7}>
            <Field
              name="AWS_SECRET_ACCESS_KEY"
              component={YBFormInput}
              type="password"
              autoComplete="new-password"
              placeholder={
                this.hasStoredSecret('AWS_SECRET_ACCESS_KEY') ? KEEP_SECRET_PLACEHOLDER : ''
              }
              disabled={this.state.enabledIAMProfile}
              className={'kube-provider-input-field'}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip title="Secret Key Id" content="Enter your AWS access key secret." />
          </Col>
        </Row>
        <Row className="config-provider-row" key={'region-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Region</div>
          </Col>
          <Col lg={7}>
            <Field
              name="region"
              component={YBFormSelect}
              options={awsRegionList}
              className={'kube-provider-input-field'}
              isDisabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Region"
              content="Select the AWS region where the customer master key is located."
            />
          </Col>
        </Row>
        <Row className="cmk-id-row" key={'cmk-id-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Customer Master Key ID</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'cmk_id'}
              component={YBFormInput}
              placeholder={'CMK ID'}
              className={'kube-provider-input-field'}
              disabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Customer Master Key Id"
              content="Enter the identifier for the customer master key. If an identifier is not entered, a CMK ID will be auto-generated."
            />
          </Col>
        </Row>
        <Row className="kms-endpoint-row" key={'kms-endpoint-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">AWS KMS Endpoint (Optional)</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'AWS_KMS_ENDPOINT'}
              component={YBFormInput}
              placeholder={'AWS KMS Endpoint'}
              className={'kube-provider-input-field'}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip title="AWS KMS Endpoint (Optional)" content="Enter your AWS KMS Endpoint." />
          </Col>
        </Row>
        {!isEdit && (
          <Row>
            <div className={'bottom-form-field'}>
              <OverlayTrigger
                placement="top"
                overlay={
                  !!values.cmk_id ? (
                    <Tooltip className="high-index">
                      Custom policy file is not needed when Customer Master Key ID is specified.
                    </Tooltip>
                  ) : (
                    <></>
                  )
                }
              >
                <div>
                  <Field
                    component={YBFormDropZone}
                    name={'cmkPolicyContent'}
                    title={'Upload CMK Policy'}
                    disabled={!!values.cmk_id}
                  />
                </div>
              </OverlayTrigger>
            </div>
          </Row>
        )}
      </Fragment>
    );
  };

  getHCVaultForm = () => {
    const isEdit = this.isEditMode();
    const isToken = this.isTokenMode();
    const isAppRole = this.isAppRoleMode();
    return (
      <Fragment>
        <Row className="config-provider-row" key={'v-url-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Vault Address</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'HC_VAULT_ADDRESS'}
              component={YBFormInput}
              placeholder={''}
              className={'kube-provider-input-field'}
              disabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Vault Address"
              content="Vault Address must be a valid URL with port number, Ex:- http://0.0.0.0:0000"
            />
          </Col>
        </Row>
        <Row className="config-provider-row" key={'v-auth-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Authentication Type</div>
          </Col>
          <Col lg={7}>
            <Field
              name="hcpAuthType"
              component={YBFormSelect}
              options={HCP_AUTHENTICATION_TYPE}
              className={'kube-provider-input-field'}
              defaultValue={DEFAULT_HCP_AUTHENTICATION_TYPE}
              onChange={({ form, field }, option) => {
                this.setState({ hcpAuthType: option });
              }}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Authentication Type"
              content="The authentication type used to connect to the Hahicorp Vault."
            />
          </Col>
        </Row>
        {isToken && (
          <Row className="config-provider-row" key={'v-token-field'}>
            <Col lg={3}>
              <div className="form-item-custom-label">Secret Token</div>
            </Col>
            <Col lg={7}>
              <Field
                name={'HC_VAULT_TOKEN'}
                component={YBFormInput}
                type="password"
                autoComplete="new-password"
                placeholder={this.hasStoredSecret('HC_VAULT_TOKEN') ? KEEP_SECRET_PLACEHOLDER : ''}
                className={'kube-provider-input-field'}
              />
            </Col>
          </Row>
        )}
        {isAppRole && (
          <Fragment>
            <Row className="config-provider-row" key={'v-role-id-field'}>
              <Col lg={3}>
                <div className="form-item-custom-label">Role ID</div>
              </Col>
              <Col lg={7}>
                <Field
                  name={'HC_VAULT_ROLE_ID'}
                  component={YBFormInput}
                  className={'kube-provider-input-field'}
                />
              </Col>
              <Col lg={1} className="config-zone-tooltip">
                <YBInfoTip
                  title="Vault Role ID"
                  content="AppRole Role ID Credentials for the provided Auth Namespace"
                />
              </Col>
            </Row>
            <Row className="config-provider-row" key={'v-secret-id-field'}>
              <Col lg={3}>
                <div className="form-item-custom-label">Secret ID</div>
              </Col>
              <Col lg={7}>
                <Field
                  name={'HC_VAULT_SECRET_ID'}
                  component={YBFormInput}
                  type="password"
                  autoComplete="new-password"
                  placeholder={
                    this.hasStoredSecret('HC_VAULT_SECRET_ID') ? KEEP_SECRET_PLACEHOLDER : ''
                  }
                  className={'kube-provider-input-field'}
                />
              </Col>
              <Col lg={1} className="config-zone-tooltip">
                <YBInfoTip
                  title="Vault Secret ID"
                  content="AppRole Secret ID Credentials for the provided Auth Namespace"
                />
              </Col>
            </Row>
            <Row className="config-provider-row" key={'v-auth-namespace-field'}>
              <Col lg={3}>
                <div className="form-item-custom-label">Auth Namespace (Optional)</div>
              </Col>
              <Col lg={7}>
                <Field
                  name={'HC_VAULT_AUTH_NAMESPACE'}
                  component={YBFormInput}
                  className={'kube-provider-input-field'}
                />
              </Col>
            </Row>
          </Fragment>
        )}
        <Row className="config-provider-row" key={'v-key-name-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Key Name (Optional)</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'HC_VAULT_KEY_NAME'}
              component={YBFormInput}
              placeholder={'key_yugabyte'}
              className={'kube-provider-input-field'}
              disabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Key Name (Optional)"
              content="Enter the key name. If key name is not specified, it will be auto set to 'key_yugabyte'"
            />
          </Col>
        </Row>
        <Row className="config-provider-row" key={'v-secret-engine-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Secret Engine</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'v_secret_engine'}
              value="transit"
              disabled={true}
              component={YBFormInput}
              className={'kube-provider-input-field'}
            />
          </Col>
        </Row>
        <Row className="config-provider-row" key={'v-mount-path-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Mount Path (Optional)</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'HC_VAULT_MOUNT_PATH'}
              placeholder={'transit/'}
              component={YBFormInput}
              className={'kube-provider-input-field'}
              disabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Mount Path (Optional)"
              content="Enter the mount path. If mount path is not specified, path will be auto set to 'transit/'"
            />
          </Col>
        </Row>
      </Fragment>
    );
  };

  getGCPForm = () => {
    const isEdit = this.isEditMode();

    return (
      <>
        <Row className="config-provider-row" key={'gcp-creds-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Service Account Credentials</div>
          </Col>
          <Col lg={7}>
            <Field
              component={YBFormDropZone}
              name={'GCP_CONFIG'}
              title={'Upload GCP Credentials (json)'}
              acceptedFiles={['.txt']}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Service Account Credentials"
              content="Service Account Credentials file ( json ), will be used for authentication."
            />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'gcp-loc-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Location</div>
          </Col>
          <Col lg={7}>
            <Field
              name="LOCATION_ID"
              component={YBFormSelect}
              options={GCP_KMS_REGIONS}
              className={'kube-provider-input-field'}
              isDisabled={isEdit}
              value={DEFAULT_GCP_LOCATION}
              defaultValue={DEFAULT_GCP_LOCATION}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Location"
              content="The geographical region where the Cloud KMS resource is stored and accessed."
            />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'gcp-key-ring-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Key Ring Name</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'KEY_RING_ID'}
              component={YBFormInput}
              placeholder={''}
              className={'kube-provider-input-field'}
              disabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Key Ring Name"
              content="Name of the key ring. If key ring with same name already exists then it will be used, else a new one will be created automatically."
            />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'gcp-crypto-key-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Crypto Key Name</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'CRYPTO_KEY_ID'}
              component={YBFormInput}
              placeholder={''}
              className={'kube-provider-input-field'}
              disabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Crypto Key Name"
              content="Name of the cryptographic key that will be used for encrypting and decrypting universe key. If crypto key with same name already exists then it will be used, else a new one will be created automatically."
            />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'gcp-protection-level-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Protection Level</div>
          </Col>
          <Col lg={7}>
            <Field
              name="PROTECTION_LEVEL"
              component={YBFormSelect}
              options={PROTECTION_LEVELS}
              className={'kube-provider-input-field'}
              isDisabled={isEdit}
              value={DEFAULT_PROTECTION}
              defaultValue={DEFAULT_PROTECTION}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Protection Level"
              content="Protection level determines how cryptographic operations are performed."
            />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'gcp-endpoint-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">KMS Endpoint (Optional)</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'GCP_KMS_ENDPOINT'}
              component={YBFormInput}
              placeholder={''}
              className={'kube-provider-input-field'}
              disabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="KMS Endpoint (Optional)"
              content="If GCP KMS has custom endpoint. Must be a valid URL."
            />
          </Col>
        </Row>
      </>
    );
  };

  getAzuForm = () => {
    const { hostInfo } = this.props;
    const isEdit = this.isEditMode();

    return (
      <>
        <Row className="config-provider-row" key={'mi-enable-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Use Managed Identity</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'enableMI'}
              component={YBCheckBox}
              disabled={hostInfo === undefined || getYBAHost(hostInfo) !== YBAHost.AZU}
              checkState={this.state.enabledMI}
              input={{
                onChange: (e) => this.setState({ enabledMI: e.target.checked })
              }}
              className={'kube-provider-input-field'}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Use Managed Identity"
              content="Select to use a managed identity attached to an Azu VM instance running the platform."
            />
          </Col>
        </Row>
        <Row className="config-provider-row" key={'azu-client-id-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Client ID</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'CLIENT_ID'}
              component={YBFormInput}
              placeholder={''}
              className={'kube-provider-input-field'}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Client ID"
              content="This is the unique identifier of an application registered in the  Azure Active Directory instance."
            />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'azu-client-secret-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Client Secret</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'CLIENT_SECRET'}
              component={YBFormInput}
              type="password"
              autoComplete="new-password"
              placeholder={this.hasStoredSecret('CLIENT_SECRET') ? KEEP_SECRET_PLACEHOLDER : ''}
              disabled={this.state.enabledMI}
              className={'kube-provider-input-field'}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Client Secret"
              content="This is the secret key of an application registered in the  Azure Active Directory instance."
            />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'azu-tenant-id-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Tenant ID</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'TENANT_ID'}
              component={YBFormInput}
              placeholder={''}
              className={'kube-provider-input-field'}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Tenant ID"
              content="This is the unique identifier of the Azure Active Directory instance."
            />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'azu-key-vault-url-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Key Vault URL</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'AZU_VAULT_URL'}
              component={YBFormInput}
              placeholder={''}
              className={'kube-provider-input-field'}
              disabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip title="Key Vault URL" content="The key vault URI in the Azure portal." />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'azu-key-name-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Key Name</div>
          </Col>
          <Col lg={7}>
            <Field
              name={'AZU_KEY_NAME'}
              component={YBFormInput}
              placeholder={''}
              className={'kube-provider-input-field'}
              disabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Key Name"
              content="Name of the master key in the Key Vault. If master key with same name already exists then it will be used, else a new one will be created automatically."
            />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'azu-algo-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Key Algorithm</div>
          </Col>
          <Col lg={7}>
            <Field
              name="AZU_KEY_ALGORITHM"
              component={YBFormSelect}
              options={AZU_PROTECTION_ALGOS}
              className={'kube-provider-input-field'}
              isDisabled={true}
              value={DEFAULT_AZU_PROTECTION_ALGO}
              defaultValue={DEFAULT_AZU_PROTECTION_ALGO}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip title="Key Algorithm" content="The key algorithm used for the master key." />
          </Col>
        </Row>

        <Row className="config-provider-row" key={'azu-key-size-field'}>
          <Col lg={3}>
            <div className="form-item-custom-label">Key Size (bits)</div>
          </Col>
          <Col lg={7}>
            <Field
              name="AZU_KEY_SIZE"
              component={YBFormSelect}
              options={KEY_SIZES}
              className={'kube-provider-input-field'}
              isDisabled={isEdit}
              value={DEFAULT_KEY_SIZE}
              defaultValue={DEFAULT_KEY_SIZE}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip title="Key Size" content="The size of the master key." />
          </Col>
        </Row>
      </>
    );
  };

  getCipherTrustForm = (values) => {
    const ciphertrustAuthType = values.ciphertrustAuthType.value;
    const ciphertrustKeyAlgorithm = values.cipherTrustKeyAlgorithm.value;
    const isEdit = this.isEditMode();
    return (
      <>
        <Row className="config-provider-row">
          <Col lg={3}>
            <div className="form-item-custom-label">CipherTrust Manager URL</div>
          </Col>
          <Col lg={7}>
            <Field name="cipherTrustManagerUrl" component={YBFormInput} disabled={isEdit} />
          </Col>
        </Row>
        <Row className="config-provider-row">
          <Col lg={3}>
            <div className="form-item-custom-label">Authentication Type</div>
          </Col>
          <Col lg={7}>
            <Field
              name="ciphertrustAuthType"
              component={YBFormSelect}
              options={CIPHERTRUST_AUTH_OPTIONS}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Authentication Type"
              content="The authentication type used to connect to the CipherTrust manager."
            />
          </Col>
        </Row>
        {ciphertrustAuthType === CipherTrustAuthType.PASSWORD ? (
          <>
            <Row className="config-provider-row">
              <Col lg={3}>
                <div className="form-item-custom-label">Username</div>
              </Col>
              <Col lg={7}>
                <Field name="cipherTrustAuthUsername" component={YBFormInput} />
              </Col>
            </Row>
            <Row className="config-provider-row">
              <Col lg={3}>
                <div className="form-item-custom-label">Password</div>
              </Col>
              <Col lg={7}>
                <Field
                  name="cipherTrustAuthPassword"
                  component={YBFormInput}
                  type="password"
                  autoComplete="new-password"
                />
              </Col>
            </Row>
          </>
        ) : (
          <Row className="config-provider-row">
            <Col lg={3}>
              <div className="form-item-custom-label">Refresh Token</div>
            </Col>
            <Col lg={7}>
              <Field
                name="cipherTrustAuthRefreshToken"
                component={YBFormInput}
                type="password"
                autoComplete="new-password"
              />
            </Col>
            <Col lg={1} className="config-zone-tooltip">
              <YBInfoTip
                title="Refresh Token"
                content="A refresh token is a long lived token which can be used instead of user credentials. It can be generated with the `ksctl tokens create` command."
              />
            </Col>
          </Row>
        )}
        <Row className="config-provider-row">
          <Col lg={3}>
            <div className="form-item-custom-label">Key Name</div>
          </Col>
          <Col lg={7}>
            <Field name="cipherTrustKeyName" component={YBFormInput} disabled={isEdit} />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Key Name"
              content="If the key name does not exist, YugabyteDB Anywhere will create a new key using the provided key name, key algorithm, and key size."
            />
          </Col>
        </Row>
        <Row className="config-provider-row">
          <Col lg={3}>
            <div className="form-item-custom-label">Key Algorithm</div>
          </Col>
          <Col lg={7}>
            <Field
              name="cipherTrustKeyAlgorithm"
              component={YBFormSelect}
              options={CIPHERTRUST_KEY_ALGORITHM_OPTIONS}
              isDisabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Key Algorithm"
              content="This field is ignored if the provided key name exists. If the key name does not exist, YugabyteDB Anywhere will create a new key using the provided key name, key algorithm, and key size."
            />
          </Col>
        </Row>
        <Row className="config-provider-row">
          <Col lg={3}>
            <div className="form-item-custom-label">Key Size</div>
          </Col>
          <Col lg={7}>
            <Field
              name="cipherTrustKeySize"
              component={YBFormSelect}
              options={CIPHERTRUST_KEY_SIZE_OPTIONS[ciphertrustKeyAlgorithm]?.options ?? []}
              isDisabled={isEdit}
            />
          </Col>
          <Col lg={1} className="config-zone-tooltip">
            <YBInfoTip
              title="Key Size"
              content="This field is ignored if the provided key name exists. If the key name does not exist, YugabyteDB Anywhere will create a new key using the provided key name, key algorithm, and key size."
            />
          </Col>
        </Row>
      </>
    );
  };

getOciForm = (values) => {
  const isEdit = this.isEditMode();
  const ociAuthType = values?.ociAuthType?.value ?? OciKmsAuthType.API_KEY;
  const isApiKeyAuth = ociAuthType === OciKmsAuthType.API_KEY;

  return (
    <>
      <Row className="config-provider-row" key={'oci-auth-type-field'}>
        <Col lg={3}>
          <div className="form-item-custom-label">Authentication Type</div>
        </Col>
        <Col lg={7}>
          <Field
            name="ociAuthType"
            component={YBFormSelect}
            options={OCI_AUTH_OPTIONS}
            className={'kube-provider-input-field'}
            isDisabled={isEdit}
          />
        </Col>
        <Col lg={1} className="config-zone-tooltip">
          <YBInfoTip
            title="Authentication Type"
            content="How YugabyteDB Anywhere authenticates with OCI KMS. Use API Key to supply OCI API signing key credentials, or Instance/Resource Principal to use the host/pod identity without storing credentials."
          />
        </Col>
      </Row>

      {isApiKeyAuth && (
        <>
          <Row className="config-provider-row" key={'user-ocid-field'}>
            <Col lg={3}>
              <div className="form-item-custom-label">User OCID</div>
            </Col>
            <Col lg={7}>
              <Field
                name={'USER_OCID'}
                component={YBFormInput}
                placeholder={'ocid1.user.oc1..aaaaaaa...'}
                className={'kube-provider-input-field'}
              />
            </Col>
            <Col lg={1} className="config-zone-tooltip">
              <YBInfoTip
                title="User OCID"
                content="OCID of the user that will be used for authentication with the OCI KMS service."
              />
            </Col>
          </Row>

          <Row className="config-provider-row" key={'tenancy-ocid-field'}>
            <Col lg={3}>
              <div className="form-item-custom-label">Tenancy OCID</div>
            </Col>
            <Col lg={7}>
              <Field
                name={'TENANCY_OCID'}
                component={YBFormInput}
                placeholder={'ocid1.tenancy.oc1..aaaaaaa...'}
                className={'kube-provider-input-field'}
              />
            </Col>
            <Col lg={1} className="config-zone-tooltip">
              <YBInfoTip
                title="Tenancy OCID"
                content="OCID of the tenancy that contains the KMS key."
              />
            </Col>
          </Row>

          <Row className="config-provider-row" key={'fingerprint-field'}>
            <Col lg={3}>
              <div className="form-item-custom-label">Fingerprint</div>
            </Col>
            <Col lg={7}>
              <Field
                name={'FINGERPRINT'}
                component={YBFormInput}
                placeholder={'20:3b:97:13:55:1c:...'}
                className={'kube-provider-input-field'}
              />
            </Col>
            <Col lg={1} className="config-zone-tooltip">
              <YBInfoTip
                title="Fingerprint"
                content="Fingerprint that will be used for authentication with the OCI "
              />
            </Col>
          </Row>

          {isEdit ? (
            <>
              <Row className="config-provider-row" key={'current-private-key-field'}>
                <Col lg={3}>
                  <div className="form-item-custom-label">Current Private Key</div>
                </Col>
                <Col lg={7}>
                  <Field
                    name={'CURRENT_PRIVATE_KEY'}
                    component={YBFormInput}
                    className={'kube-provider-input-field'}
                    disabled={true}
                  />
                </Col>
                <Col lg={1} className="config-zone-tooltip">
                  <YBInfoTip
                    title="Current Private Key"
                    content="Masked value of the private key currently configured for this KMS config."
                  />
                </Col>
              </Row>

              <Row className="config-provider-row" key={'change-private-key-field'}>
                <Col lg={3}>
                  <div className="form-item-custom-label">Change Private Key</div>
                </Col>
                <Col lg={7}>
                  <Field name={'editOciPrivateKey'} component={YBFormToggle} />
                </Col>
                <Col lg={1} className="config-zone-tooltip">
                  <YBInfoTip
                    title="Change Private Key"
                    content="Enable to upload a new PEM private key file for this KMS config."
                  />
                </Col>
              </Row>

              {values?.editOciPrivateKey && (
                <Row className="config-provider-row" key={'private-key-field'}>
                  <Col lg={3}>
                    <div className="form-item-custom-label">Private Key</div>
                  </Col>
                  <Col lg={7}>
                    <Field
                      name={'PRIVATE_KEY'}
                      component={YBFormDropZone}
                      title={'Upload API Private Key PEM File'}
                    />
                  </Col>
                  <Col lg={1} className="config-zone-tooltip">
                    <YBInfoTip
                      title="Private Key"
                      content="PEM private key file that will be used for authentication with the OCI KMS service."
                    />
                  </Col>
                </Row>
              )}
            </>
          ) : (
            <Row className="config-provider-row" key={'private-key-field'}>
              <Col lg={3}>
                <div className="form-item-custom-label">Private Key</div>
              </Col>
              <Col lg={7}>
                <Field
                  name={'PRIVATE_KEY'}
                  component={YBFormDropZone}
                  title={'Upload API Private Key PEM File'}
                />
              </Col>
              <Col lg={1} className="config-zone-tooltip">
                <YBInfoTip
                  title="Private Key"
                  content="PEM private key file that will be used for authentication with the OCI KMS service."
                />
              </Col>
            </Row>
          )}
        </>
      )}

      <Row className="config-provider-row" key={'oci-region-field'}>
        <Col lg={3}>
          <div className="form-item-custom-label">Region</div>
        </Col>
        <Col lg={7}>
          <Field
            name="OCI_REGION"
            component={YBFormSelect}
            options={OCI_KMS_Region}
            className={'kube-provider-input-field'}
            isDisabled={isEdit}
          />
        </Col>
        <Col lg={1} className="config-zone-tooltip">
          <YBInfoTip
            title="Region"
            content="OCI region where the vault and key are located."
          />
        </Col>
      </Row>
      
      <Row className="config-provider-row" key={'oci-compartment-ocid-field'}>
        <Col lg={3}>
          <div className="form-item-custom-label">Compartment OCID</div>
        </Col>
        <Col lg={7}>
          <Field
            name={'OCI_COMPARTMENT_OCID'}
            component={YBFormInput}
            placeholder={'ocid1.compartment.oc1..aaaaaaa...'}
            className={'kube-provider-input-field'}
          />
        </Col>
        <Col lg={1} className="config-zone-tooltip">
          <YBInfoTip
            title="Compartment OCID"
            content="OCID of the compartment where the key will be created."
          />
        </Col>
      </Row>
      
      <Row className="config-provider-row" key={'oci-vault-ocid-field'}>
        <Col lg={3}>
          <div className="form-item-custom-label">Vault OCID</div>
        </Col>
        <Col lg={7}>
          <Field
            name={'OCI_VAULT_OCID'}
            component={YBFormInput}
            placeholder={'ocid1.vault.oc1..aaaaaaa...'}
            className={'kube-provider-input-field'}
            disabled={isEdit}
          />
        </Col>
        <Col lg={1} className="config-zone-tooltip">
          <YBInfoTip
            title="Vault OCID"
            content="OCID of the KMS vault that will contain the encryption key."
          />
        </Col>
      </Row>
      
      <Row className="config-provider-row" key={'oci-key-name-field'}>
  <Col lg={3}>
    <div className="form-item-custom-label">Key Name</div>
  </Col>
  <Col lg={7}>
    <Field
      name={'OCI_KEY_NAME'}
      component={YBFormInput}
      placeholder={'yba-master-key'}
      className={'kube-provider-input-field'}
      disabled={isEdit}
    />
  </Col>
  <Col lg={1} className="config-zone-tooltip">
    <YBInfoTip
      title="Key Name"
      content="Display name of the OCI Vault key. If a key with this name exists, YBA will use it; otherwise it will create one."
    />
  </Col>
</Row>

    </>
  );
};


  displayFormContent = (provider, values) => {
    if (!provider) {
      return this.getAWSForm(values);
    }
    switch (provider.value) {
      case 'SMARTKEY':
        return this.getSmartKeyForm();
      case KmsProvider.AWS:
        return this.getAWSForm(values);
      case KmsProvider.HASHICORP:
        return this.getHCVaultForm();
      case KmsProvider.GCP:
        return this.getGCPForm();
      case KmsProvider.AZU:
        return this.getAzuForm();
      case KmsProvider.CIPHERTRUST:
        return this.getCipherTrustForm(values);
      case KmsProvider.OCI:
        return this.getOciForm(values);
      default:
        return this.getAWSForm(values);
    }
  };

  openCreateConfigForm = () => {
    this.setState({ listView: false });
  };

  handleEdit = ({ credentials, metadata }) => {
    const formData = { ...credentials, ...metadata };
    const storedSecretFields = EDIT_MODE_SECRET_FIELDS.filter((field) => credentials[field]);
    EDIT_MODE_SECRET_FIELDS.forEach((field) => {
      formData[field] = '';
    });
    const { provider } = metadata;
    const {
      AWS_REGION,
      PROTECTION_LEVEL,
      LOCATION_ID,
      AZU_KEY_ALGORITHM,
      AZU_KEY_SIZE
    } = credentials;
    if (provider) {
      formData.kmsProvider = allKmsConfigTypes.find((config) => config.value === provider);
    }
    if (AWS_REGION) {
      formData.region = awsRegionList.find((region) => region.value === AWS_REGION);
    }
    if (PROTECTION_LEVEL) {
      formData.PROTECTION_LEVEL = PROTECTION_LEVELS.find(
        (protection) => protection.value === PROTECTION_LEVEL
      );
    }
    if (LOCATION_ID) {
      formData.LOCATION_ID = GCP_KMS_REGIONS_FLATTENED.find(
        (region) => region.value === LOCATION_ID
      );
    }

    if (AZU_KEY_ALGORITHM) {
      formData.AZU_KEY_ALGORITHM = AZU_PROTECTION_ALGOS.find(
        (algo) => algo.value === AZU_KEY_ALGORITHM
      );
    }

    if (AZU_KEY_SIZE) {
      formData.AZU_KEY_SIZE = KEY_SIZES.find((keysize) => keysize.value === AZU_KEY_SIZE);
    }

    if (provider === KmsProvider.OCI) {
      formData.ociAuthType =
        OCI_AUTH_OPTIONS.find((authOption) => authOption.value === credentials.ociAuthType) ??
        DEFAULT_OCI_AUTH_OPTION;
      formData.USER_OCID = credentials.ociUserId;
      formData.TENANCY_OCID = credentials.ociTenancyId;
      formData.FINGERPRINT = credentials.ociFingerprint;
      formData.CURRENT_PRIVATE_KEY = credentials.ociPrivateKeyContent;
      formData.editOciPrivateKey = false;
      formData.OCI_COMPARTMENT_OCID = credentials.ociCompartmentId;
      formData.OCI_VAULT_OCID = credentials.ociVaultId;
      formData.OCI_KEY_NAME = credentials.ociKeyName;
      if (credentials.ociRegion) {
        formData.OCI_REGION = OCI_KMS_Region.find(
          (region) => region.value === credentials.ociRegion
        );
      }
    }

    if (provider === KmsProvider.CIPHERTRUST) {
      formData.cipherTrustManagerUrl = credentials.CIPHERTRUST_MANAGER_URL;
      formData.ciphertrustAuthType = CIPHERTRUST_AUTH_OPTIONS.find(
        (authOption) => authOption.value === credentials.AUTH_TYPE
      );
      if (credentials.AUTH_TYPE === CipherTrustAuthType.PASSWORD) {
        formData.cipherTrustAuthUsername = credentials.USERNAME;
      }
      formData.cipherTrustKeyName = credentials.KEY_NAME;
      formData.cipherTrustKeyAlgorithm = CIPHERTRUST_KEY_ALGORITHM_OPTIONS.find(
        (keyAlgorithmOption) => keyAlgorithmOption.value === credentials.KEY_ALGORITHM
      );
      formData.cipherTrustKeySize = CIPHERTRUST_KEY_SIZE_OPTIONS[
        formData.cipherTrustKeyAlgorithm?.value
      ]?.options.find((keySizeOption) => keySizeOption.value === credentials.KEY_SIZE);
    }

    this.setState({
      listView: false,
      hcpAuthType: DEFAULT_HCP_AUTHENTICATION_TYPE,
      mode: 'EDIT',
      formData,
      storedSecretFields
    });
  };

  deleteAuthConfig = (configUUID) => {
    const { configList, deleteKMSConfig, fetchKMSConfigList } = this.props;
    deleteKMSConfig(configUUID).then(() => {
      if (configList.data.length < 1) this.setState({ listView: false });
      else fetchKMSConfigList();
    });
  };

  refreshKMSToken = (configUUID) => {
    const { refreshKMSConfig } = this.props;
    refreshKMSConfig(configUUID);
  };

  /**
   * Shows list view on click of cancel button by turning the listView flag ON.
   */
  showListView = () => {
    this.setState({
      listView: true,
      mode: 'NEW',
      hcpAuthType: DEFAULT_HCP_AUTHENTICATION_TYPE,
      formData: DEFAULT_FORM_DATA
    });
  };

  isValidUrl = (url) => {
    try {
      new URL(url);
    } catch (e) {
      return false;
    }
    return true;
  };

  render() {
    const { configList, featureFlags, currentUserInfo, runtimeConfigs } = this.props;
    const { listView, enabledIAMProfile, formData, enabledMI } = this.state;
    const isAdmin = ['Admin', 'SuperAdmin'].includes(currentUserInfo.role);
    const isEdit = this.isEditMode();
    const isToken = this.isTokenMode();
    const isAppRole = this.isAppRoleMode();

    if (getPromiseState(configList).isInit() || getPromiseState(configList).isLoading()) {
      return <YBLoadingCircleIcon />;
    } else {
      //feature flagging
      const isHCVaultEnabled =
        featureFlags.test.enableHCVault || featureFlags.released.enableHCVault;
      const isGcpKMSEnabled = featureFlags.test.enableGcpKMS || featureFlags.released.enableGcpKMS;
      const isAzuKMSEnabled = featureFlags.test.enableAzuKMS || featureFlags.released.enableAzuKMS;
      const isCipherTrustKmsEnabled =
        runtimeConfigs?.data?.configEntries?.find(
          (c) => c.key === RuntimeConfigKey.CIPHERTRUST_KMS_ENABLE
        )?.value === 'true';

      const kmsConfigTypes = allKmsConfigTypes.filter((configType) => {
        return (
          ![
            KmsProvider.HASHICORP,
            KmsProvider.GCP,
            KmsProvider.AZU,
            KmsProvider.CIPHERTRUST
          ].includes(configType.value) ||
          (configType.value === KmsProvider.HASHICORP && isHCVaultEnabled) ||
          (configType.value === KmsProvider.GCP && isGcpKMSEnabled) ||
          (configType.value === KmsProvider.AZU && isAzuKMSEnabled) ||
          (configType.value === KmsProvider.CIPHERTRUST && isCipherTrustKmsEnabled)
        );
      });

      let configs = configList.data;
      configs = configs
        ? configs.filter((config) => {
            return (
              ![KmsProvider.HASHICORP, KmsProvider.GCP, KmsProvider.AZU].includes(
                config.metadata.provider
              ) ||
              (config.metadata.provider === KmsProvider.HASHICORP && isHCVaultEnabled) ||
              (config.metadata.provider === KmsProvider.GCP && isGcpKMSEnabled) ||
              (config.metadata.provider === KmsProvider.AZU && isAzuKMSEnabled)
            );
          })
        : [];

      //feature flagging

      if (listView) {
        return (
          <ListKeyManagementConfigurations
            configs={configs}
            onCreate={this.openCreateConfigForm}
            onDelete={this.deleteAuthConfig}
            onEdit={this.handleEdit}
            isAdmin={isAdmin}
            isCipherTrustKmsEnabled={isCipherTrustKmsEnabled}
            refreshKMSToken={this.refreshKMSToken}
          />
        );
      }

      const validationSchema = Yup.object().shape({
        name: Yup.string().required('Name is Required'),
        kmsProvider: Yup.object().required('Provider name is Required'),
        //Smart Key
        api_key: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === 'SMARTKEY' && !this.hasStoredSecret('api_key'),
          then: Yup.mixed().required('API key is Required')
        }),
        base_url: Yup.string(),

        //Aws KMS
        AWS_ACCESS_KEY_ID: Yup.string().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.AWS && !enabledIAMProfile,
          then: Yup.string().required('Access Key ID is Required')
        }),

        AWS_SECRET_ACCESS_KEY: Yup.string().when('kmsProvider', {
          is: (provider) =>
            provider?.value === KmsProvider.AWS &&
            !enabledIAMProfile &&
            !this.hasStoredSecret('AWS_SECRET_ACCESS_KEY'),
          then: Yup.string().required('Secret Key ID is Required')
        }),

        region: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.AWS,
          then: Yup.mixed().required('AWS Region is Required')
        }),

        cmkPolicyContent: Yup.string(),
        cmk_id: Yup.string(),

        // HC Vault
        HC_VAULT_ADDRESS: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.HASHICORP,
          then: Yup.string()
            .matches(/^(?:http(s)?:\/\/)?[\w.-]+(?:[\w-]+)+:\d+/, {
              message: 'Vault Address must be a valid URL with port number'
            })
            .required('Vault Address is Required')
        }),

        HC_VAULT_TOKEN: Yup.mixed().when('kmsProvider', {
          is: (provider) =>
            provider?.value === KmsProvider.HASHICORP &&
            isToken &&
            !this.hasStoredSecret('HC_VAULT_TOKEN'),
          then: Yup.mixed().required('Secret Token is Required')
        }),

        HC_VAULT_ROLE_ID: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.HASHICORP && isAppRole,
          then: Yup.mixed().required('Role ID is Required')
        }),

        HC_VAULT_SECRET_ID: Yup.mixed().when('kmsProvider', {
          is: (provider) =>
            provider?.value === KmsProvider.HASHICORP &&
            isAppRole &&
            !this.hasStoredSecret('HC_VAULT_SECRET_ID'),
          then: Yup.mixed().required('Secret ID is Required')
        }),

        //GCP KMS
        GCP_CONFIG: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.GCP,
          then: Yup.mixed().required('GCP Credentials are Required')
        }),
        LOCATION_ID: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.GCP,
          then: Yup.object().required('Location is Required')
        }),
        PROTECTION_LEVEL: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.GCP,
          then: Yup.object().required('Protection Level is Required')
        }),
        KEY_RING_ID: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.GCP,
          then: Yup.string().required('Key Ring Name is Required')
        }),
        CRYPTO_KEY_ID: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.GCP,
          then: Yup.string().required('Crypto Key Name is Required')
        }),
        GCP_KMS_ENDPOINT: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.GCP,
          then: Yup.string().test(
            'is-url-valid',
            'GCP KMS Custom Endpoint must be a valid URL',
            (value) => !value || this.isValidUrl(value) //not a required field
          )
        }),

        //Azu KMS
        CLIENT_ID: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.AZU,
          then: Yup.mixed().required('Client ID is required')
        }),
        CLIENT_SECRET: Yup.mixed().when('kmsProvider', {
          is: (provider) =>
            provider?.value === KmsProvider.AZU &&
            !enabledMI &&
            !this.hasStoredSecret('CLIENT_SECRET'),
          then: Yup.string().required('Client Secret is Required')
        }),
        TENANT_ID: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.AZU,
          then: Yup.string().required('Tenant ID is Required')
        }),
        AZU_KEY_NAME: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.AZU,
          then: Yup.string().required('Key Name is Required')
        }),
        AZU_KEY_ALGORITHM: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.AZU,
          then: Yup.object().required('Key Algorithm is Required')
        }),
        AZU_KEY_SIZE: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.AZU,
          then: Yup.object().required('Key Size is Required')
        }),
        AZU_VAULT_URL: Yup.mixed().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.AZU,
          then: Yup.string()
            .required('Key Vault URL is Required')
            .test('is-url-valid', 'Key Vault URL must be a valid URL', (value) =>
              this.isValidUrl(value)
            )
        }),

        // CipherTrust KMS
        cipherTrustManagerUrl: Yup.string().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.CIPHERTRUST,
          then: Yup.string().required('CipherTrust Manager URL is Required')
        }),
        ciphertrustAuthType: Yup.object().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.CIPHERTRUST,
          then: Yup.object().required('Authentication type is Required')
        }),
        cipherTrustAuthUsername: Yup.string().when(['kmsProvider', 'ciphertrustAuthType'], {
          is: (provider, ciphertrustAuthType) =>
            provider?.value === KmsProvider.CIPHERTRUST &&
            ciphertrustAuthType?.value === CipherTrustAuthType.PASSWORD,
          then: Yup.string().required('Username is required')
        }),
        cipherTrustAuthPassword: Yup.string().when(['kmsProvider', 'ciphertrustAuthType'], {
          is: (provider, ciphertrustAuthType) =>
            provider?.value === KmsProvider.CIPHERTRUST &&
            ciphertrustAuthType?.value === CipherTrustAuthType.PASSWORD,
          then: Yup.string().required('Password is required')
        }),
        cipherTrustAuthRefreshToken: Yup.string().when(['kmsProvider', 'ciphertrustAuthType'], {
          is: (provider, ciphertrustAuthType) =>
            provider?.value === KmsProvider.CIPHERTRUST &&
            ciphertrustAuthType?.value === CipherTrustAuthType.REFRESH_TOKEN,
          then: Yup.string().required('Refresh token is required')
        }),
        cipherTrustKeyName: Yup.string().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.CIPHERTRUST,
          then: Yup.string().required('Key name is Required')
        }),
        cipherTrustKeyAlgorithm: Yup.object().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.CIPHERTRUST,
          then: Yup.object().required('Key algorithm is Required')
        }),
        cipherTrustKeySize: Yup.object().when('kmsProvider', {
          is: (provider) => provider?.value === KmsProvider.CIPHERTRUST,
          then: Yup.object().required('Key size is Required')
        }),

        // OCI KMS
        PRIVATE_KEY: Yup.mixed().when(['kmsProvider', 'ociAuthType', 'editOciPrivateKey'], {
          is: (provider, ociAuthType, editOciPrivateKey) =>
            provider?.value === KmsProvider.OCI &&
            ociAuthType?.value === OciKmsAuthType.API_KEY &&
            (!isEdit || editOciPrivateKey),
          then: Yup.mixed().required('Private Key is Required')
        })
      });

      return (
        <div className="provider-config-container kms-config-form">
          <Formik
            initialValues={formData}
            validationSchema={validationSchema}
            onSubmit={(values) => {
              isEdit ? this.onEditSubmit(values) : this.onSubmit(values);
            }}
          >
            {({ handleSubmit, values, touched }) => {
              const isSaveDisabled = isEdit && !Object.keys(touched).length;
              return (
                <form onSubmit={handleSubmit}>
                  <Row>
                    <Col lg={8}>
                      <Row className="config-name-row" key={'name-field'}>
                        <Col lg={3}>
                          <div className="form-item-custom-label">Configuration Name</div>
                        </Col>
                        <Col lg={7}>
                          <Field
                            name={'name'}
                            component={YBFormInput}
                            placeholder={'Configuration Name'}
                            className={'kube-provider-input-field'}
                            disabled={isEdit}
                          />
                        </Col>
                        <Col lg={1} className="config-zone-tooltip">
                          <YBInfoTip
                            title="Configuration Name"
                            content="The name of the KMS configuration (Required)."
                          />
                        </Col>
                      </Row>
                      <Row className="config-provider-row" key={'provider-field'}>
                        <Col lg={3}>
                          <div className="form-item-custom-label">KMS Provider</div>
                        </Col>
                        <Col lg={7}>
                          <Field
                            name="kmsProvider"
                            placeholder="Provider name"
                            component={YBFormSelect}
                            options={kmsConfigTypes}
                            className={'kube-provider-input-field'}
                            isDisabled={isEdit}
                          />
                        </Col>
                      </Row>
                      {this.displayFormContent(values.kmsProvider, values)}
                    </Col>
                  </Row>
                  <div className="form-action-button-container">
                    <YBButton
                      disabled={isSaveDisabled}
                      btnText="Save"
                      btnClass="btn btn-orange"
                      btnType="submit"
                    />
                    <YBButton btnText="Cancel" btnClass="btn" onClick={this.showListView} />
                  </div>
                </form>
              );
            }}
          </Formik>
        </div>
      );
    }
  }
}
export default KeyManagementConfiguration;
