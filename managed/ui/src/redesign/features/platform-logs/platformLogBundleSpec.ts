import {
  SupportBundleComponentType,
  SupportBundleCreateSpec,
  SupportBundleSizeEstimateResponse
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';

/**
 * A bundle of the YBA application logs alone, collected without a universe.
 *
 * The universe-less endpoint doesn't build specs from YBA's manifest, so the request has to name
 * the manifest's ApplicationLogs entry itself. YBA validates the script and entrypoint against the
 * manifest and replaces the tar path with its own.
 */
export const toPlatformLogBundleSpec = (range: {
  start: Date;
  end: Date;
}): SupportBundleCreateSpec => ({
  components: [SupportBundleComponentType.YBAComponent],
  yba_component_specs: [
    {
      component_name: 'ApplicationLogs',
      script_path: 'bin/yba_utils.sh',
      params: ['create_application_logs_bundle'],
      remote_tar_path: '/tmp/application-logs.tar.gz'
    }
  ],
  start_date: range.start.toISOString(),
  end_date: range.end.toISOString()
});

export const getEstimatedBundleBytes = (estimate: SupportBundleSizeEstimateResponse): number =>
  Object.values(estimate.data ?? {})
    .flatMap((componentSizes) => Object.values(componentSizes ?? {}))
    .reduce<number>((total, bytes) => total + (Number(bytes) || 0), 0);
