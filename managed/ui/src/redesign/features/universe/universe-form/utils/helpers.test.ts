import { describe, expect, it } from 'vitest';
import { getFormData, getUserIntent, withPrimaryTlsSettings } from './helpers';
import {
  CloudType,
  ClusterType,
  DEFAULT_FORM_DATA,
  K8sEncryptionOption,
  UniverseDetails,
  UniverseFormData
} from './dto';

const FEATURE_FLAGS = { test: {}, released: {} };

const makeUniverse = ({
  providerType,
  enableNodeToNodeEncrypt,
  enableClientToNodeEncrypt,
  rootCA = 'root-ca',
  clientRootCA = 'root-ca',
  rootAndClientRootCASame = true
}: {
  providerType: CloudType;
  enableNodeToNodeEncrypt: boolean;
  enableClientToNodeEncrypt: boolean;
  rootCA?: string;
  clientRootCA?: string;
  rootAndClientRootCASame?: boolean;
}) =>
  ({
    rootCA,
    clientRootCA,
    rootAndClientRootCASame,
    communicationPorts: {},
    encryptionAtRestConfig: {},
    clusters: [
      {
        uuid: 'primary-uuid',
        clusterType: ClusterType.PRIMARY,
        userIntent: {
          universeName: 'test-universe',
          provider: 'provider-uuid',
          providerType,
          enableNodeToNodeEncrypt,
          enableClientToNodeEncrypt
        },
        placementInfo: { cloudList: [] }
      }
    ]
  }) as unknown as UniverseDetails;

const makeFormData = (
  provider: CloudType,
  instanceConfig: Partial<UniverseFormData['instanceConfig']>
): UniverseFormData => ({
  ...DEFAULT_FORM_DATA,
  cloudConfig: {
    ...DEFAULT_FORM_DATA.cloudConfig,
    provider: {
      code: provider,
      uuid: 'provider-uuid'
    } as UniverseFormData['cloudConfig']['provider']
  },
  instanceConfig: { ...DEFAULT_FORM_DATA.instanceConfig, ...instanceConfig }
});

describe('getFormData encryption in transit', () => {
  it('loads a K8s universe with client-to-node only without the provider config', () => {
    const data = getFormData(
      makeUniverse({
        providerType: CloudType.kubernetes,
        enableNodeToNodeEncrypt: false,
        enableClientToNodeEncrypt: true
      }),
      ClusterType.PRIMARY
    );

    expect(data.instanceConfig.enableClientToNodeEncrypt).toBe(true);
    expect(data.instanceConfig.enableNodeToNodeEncrypt).toBe(false);
    expect(data.instanceConfig.rootAndClientRootCASame).toBe(false);
    expect(data.instanceConfig.enableTLS).toBe(true);
    expect(data.instanceConfig.k8sEncryptionType).toBe(K8sEncryptionOption.ClienToNode);
  });

  it('keeps the stored CA settings for a VM universe', () => {
    const data = getFormData(
      makeUniverse({
        providerType: CloudType.aws,
        enableNodeToNodeEncrypt: true,
        enableClientToNodeEncrypt: false,
        clientRootCA: 'client-ca'
      }),
      ClusterType.PRIMARY
    );

    expect(data.instanceConfig.rootAndClientRootCASame).toBe(true);
    expect(data.instanceConfig.clientRootCA).toBe('');
    expect(data.instanceConfig.enableTLS).toBeUndefined();
  });
});

describe('getUserIntent client-to-node encryption', () => {
  it('keeps client-to-node on when editing a K8s universe with client-to-node only', () => {
    const formData = getFormData(
      makeUniverse({
        providerType: CloudType.kubernetes,
        enableNodeToNodeEncrypt: false,
        enableClientToNodeEncrypt: true
      }),
      ClusterType.PRIMARY
    );
    // ClientCAAndRootCASameField used to force this to true on load; the intent must not follow it.
    formData.instanceConfig.rootAndClientRootCASame = true;

    const intent = getUserIntent({ formData }, ClusterType.PRIMARY, FEATURE_FLAGS);

    expect(intent.enableClientToNodeEncrypt).toBe(true);
    expect(intent.enableNodeToNodeEncrypt).toBe(false);
  });

  it('keeps the loaded value when editing or adding a read replica to a VM universe', () => {
    const formData = makeFormData(CloudType.aws, {
      rootAndClientRootCASame: true,
      enableNodeToNodeEncrypt: false,
      enableClientToNodeEncrypt: true
    });

    expect(
      getUserIntent({ formData }, ClusterType.PRIMARY, FEATURE_FLAGS).enableClientToNodeEncrypt
    ).toBe(true);
    expect(
      getUserIntent({ formData }, ClusterType.ASYNC, FEATURE_FLAGS).enableClientToNodeEncrypt
    ).toBe(true);
  });

  it('derives client-to-node from node-to-node when creating a VM universe with the same CA', () => {
    const formData = makeFormData(CloudType.aws, {
      rootAndClientRootCASame: true,
      enableNodeToNodeEncrypt: false,
      enableClientToNodeEncrypt: true
    });

    expect(
      getUserIntent({ formData }, ClusterType.PRIMARY, FEATURE_FLAGS, true)
        .enableClientToNodeEncrypt
    ).toBe(false);
  });

  it('uses the K8s encryption field values when creating a K8s universe', () => {
    const formData = makeFormData(CloudType.kubernetes, {
      rootAndClientRootCASame: true,
      enableNodeToNodeEncrypt: false,
      enableClientToNodeEncrypt: true
    });

    expect(
      getUserIntent({ formData }, ClusterType.PRIMARY, FEATURE_FLAGS, true)
        .enableClientToNodeEncrypt
    ).toBe(true);
  });
});

describe('withPrimaryTlsSettings', () => {
  it('gives a read replica the primary TLS flags', () => {
    const rrIntent = {
      universeName: 'rr',
      enableNodeToNodeEncrypt: true,
      enableClientToNodeEncrypt: true
    };

    expect(
      withPrimaryTlsSettings(rrIntent, {
        enableNodeToNodeEncrypt: true,
        enableClientToNodeEncrypt: false
      })
    ).toEqual({
      universeName: 'rr',
      enableNodeToNodeEncrypt: true,
      enableClientToNodeEncrypt: false
    });
  });

  it('keeps the read replica intent when there is no primary', () => {
    const rrIntent = { enableNodeToNodeEncrypt: false, enableClientToNodeEncrypt: true };
    expect(withPrimaryTlsSettings(rrIntent, undefined)).toBe(rrIntent);
  });
});
