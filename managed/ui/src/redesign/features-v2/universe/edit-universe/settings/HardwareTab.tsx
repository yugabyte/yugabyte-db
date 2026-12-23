import {
  getClusterByType,
  getClusterProviderSpec,
  getClusterProviderUuids,
  hasDedicatedNodesForCluster,
  isKubernetesCluster,
  useEditUniverseContext
} from '../EditUniverseUtils';
import { MasterTserverDedicatedView } from '../edit-hardware/MasterTserverDedicatedView';
import { NonDedicatedView } from '../edit-hardware/NonDedicatedView';
import { MultiProviderHardwareView } from '../edit-hardware/MultiProviderHardwareView';
import { ClusterSpecClusterType } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { useRuntimeConfigValues } from '../../create-universe/helpers/utils';

export const HardwareTab = () => {
  const { universeData } = useEditUniverseContext();
  const primaryCluster = getClusterByType(universeData!, ClusterSpecClusterType.PRIMARY);
  const isK8s = isKubernetesCluster(primaryCluster);
  const readReplicaCluster = getClusterByType(universeData!, ClusterSpecClusterType.ASYNC);
  const { useK8CustomResources, enableMultiProviderUi } = useRuntimeConfigValues(
    getClusterProviderSpec(primaryCluster)?.provider
  );
  const hasDedicatedTo =
    (isK8s && useK8CustomResources) || hasDedicatedNodesForCluster(universeData!, primaryCluster);
  const providerCount = new Set([
    ...getClusterProviderUuids(primaryCluster),
    ...getClusterProviderUuids(readReplicaCluster)
  ]).size;
  if (enableMultiProviderUi && !isK8s && providerCount > 1) {
    return <MultiProviderHardwareView dedicated={hasDedicatedTo} />;
  }
  return hasDedicatedTo ? <MasterTserverDedicatedView /> : <NonDedicatedView />;
};
