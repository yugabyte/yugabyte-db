import { useEffect, useState } from 'react';
import { UseFormReturn } from 'react-hook-form';
import { CloudType } from '../../../../features/universe/universe-form/utils/dto';
import { GeneralSettingsProps } from '../steps/general-settings/dtos';
import { CLOUD } from '../fields/FieldNames';
import { includesKubernetesCloud } from './providerConfigurations';

/**
 * The library span toggle cannot be disabled. Kubernetes stays single-cloud: turning span on with
 * Kubernetes selected reverts to the single Kubernetes selection. Returns whether to warn.
 */
export const useKubernetesSpanGuard = (
  cloud: GeneralSettingsProps['cloud'],
  setValue: UseFormReturn<GeneralSettingsProps>['setValue']
): boolean => {
  const [showWarning, setShowWarning] = useState(false);
  useEffect(() => {
    if (Array.isArray(cloud) && includesKubernetesCloud(cloud)) {
      setValue(CLOUD, CloudType.kubernetes, { shouldValidate: true });
      setShowWarning(true);
    } else if (cloud !== CloudType.kubernetes) {
      setShowWarning(false);
    }
  }, [cloud, setValue]);
  return showWarning;
};
