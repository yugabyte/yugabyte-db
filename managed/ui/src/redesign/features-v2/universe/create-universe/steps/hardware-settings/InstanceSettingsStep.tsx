import { forwardRef, useContext } from 'react';
import { useRuntimeConfigValues } from '@app/redesign/features-v2/universe/create-universe/helpers/utils';
import {
  CreateUniverseContext,
  CreateUniverseContextMethods,
  StepsRef
} from '../../CreateUniverseContext';
import {
  isMultiProvider
} from '../../helpers/providerConfigurations';
import { InstanceSettingsForm, InstanceSettingsProps } from './InstanceSettings';
import { MultiProviderInstanceSettings } from './MultiProviderInstanceSettings';

/** Create-universe step entry: multi-provider UI vs existing single-provider form. */
export const InstanceSettingsStep = forwardRef<StepsRef, InstanceSettingsProps>((props, ref) => {
  const [{ generalSettings }] = useContext(
    CreateUniverseContext
  ) as unknown as CreateUniverseContextMethods;

  const { enableMultiProviderUi } = useRuntimeConfigValues();

  if (
    !props.embedded &&
    !props.editMode &&
    enableMultiProviderUi &&
    isMultiProvider(generalSettings)
  ) {
    return <MultiProviderInstanceSettings ref={ref} />;
  }

  return <InstanceSettingsForm ref={ref} {...props} />;
});

InstanceSettingsStep.displayName = 'InstanceSettingsStep';
