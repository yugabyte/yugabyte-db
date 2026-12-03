// Copyright YugabyteDB, Inc.

import { FC } from 'react';
import { CloudIconBox } from '../../../../features-v2/universe/create-universe/helpers/CloudIconBox';

export const CLOUD_LABELS: Record<string, string> = {
  aws: 'AWS',
  gcp: 'GCP',
  azu: 'Azure',
  kubernetes: 'Kubernetes',
  onprem: 'On-prem',
  oci: 'OCI'
};

export const cloudLabel = (code: string) => CLOUD_LABELS[code] ?? code.toUpperCase();

export const CloudIcon: FC<{ code: string; size?: number }> = ({ code, size = 16 }) => (
  <CloudIconBox code={code} size={size} />
);
