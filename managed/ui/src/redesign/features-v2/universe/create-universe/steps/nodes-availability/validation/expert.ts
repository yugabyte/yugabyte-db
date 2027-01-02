import * as Yup from 'yup';
import { values } from 'lodash';
import { ValidationArgs, ValidationMetrics } from './common';
import { inferResilience } from '../../../CreateUniverseUtils';
import { FaultToleranceType } from '../../resilence-regions/dtos';
import { validateOnPremFreeNodesPerAz } from './onPrem';

type ExpertValidationArgs = ValidationArgs & {
  metrics: ValidationMetrics;
  replicationFactor?: number;
  multiProvider?: boolean;
};

export function validateExpertRules({
  availabilityZones,
  path,
  createError,
  onPremContext,
  resilienceAndRegionsProps,
  replicationFactor,
  multiProvider,
  metrics
}: ExpertValidationArgs): Yup.ValidationError[] {
  const fieldErrors: Yup.ValidationError[] = [];
  if (!resilienceAndRegionsProps) {
    return fieldErrors;
  }

  const expertRf = replicationFactor ?? 1;



  const inferred = inferResilience(resilienceAndRegionsProps, {
    availabilityZones,
    replicationFactor: expertRf,
    useDedicatedNodes: false
  });

  if (inferred === null) {
    fieldErrors.push(
      createError({
        path,
        message: 'errMsg.expertResilienceUninferable'
      })
    );
    fieldErrors.push(
      createError({
        path: 'availabilityZones'
      })
    );
    return fieldErrors;
  }

  // Same rule as Guided: multi-provider universes cannot rely on node-level resilience alone.
  if (multiProvider && inferred === FaultToleranceType.NODE_LEVEL) {
    fieldErrors.push(createError({ path, message: 'errMsg.multiProviderNodeLevel' }));
    fieldErrors.push(
      createError({ path: 'availabilityZones', message: 'errMsg.multiProviderNodeLevel' })
    );
  }

  // Expert mode requires at least RF nodes in the current placement.
  if (metrics.nodeCounts < expertRf) {
    fieldErrors.push(
      createError({
        path,
        message: 'errMsg.expertResilienceUninferable'
      })
    );
    fieldErrors.push(
      createError({
        path: 'availabilityZones'
      })
    );
  }

  const hasBlankAzSelection = values(availabilityZones)
    .flat()
    .some((zone) => !zone.name);
  if (hasBlankAzSelection) {
    fieldErrors.push(
      createError({
        path,
        message: 'errMsg.expertAzBlank'
      })
    );
    fieldErrors.push(
      createError({
        path: 'availabilityZones'
      })
    );
    return fieldErrors;
  }

  fieldErrors.push(
    ...validateOnPremFreeNodesPerAz({
      availabilityZones,
      path,
      createError,
      onPremContext,
      resilienceAndRegionsProps
    })
  );

  return fieldErrors;
}

