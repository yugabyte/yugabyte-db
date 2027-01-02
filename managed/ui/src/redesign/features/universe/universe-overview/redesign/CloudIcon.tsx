// Copyright YugabyteDB, Inc.

import { FC } from 'react';
import { CloudIconBox } from '../../../../features-v2/universe/create-universe/helpers/CloudIconBox';

export const CloudIcon: FC<{ code: string; size?: number }> = ({ code, size = 16 }) => (
  <CloudIconBox code={code} size={size} />
);
