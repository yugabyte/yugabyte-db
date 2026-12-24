import { useEffect, useState } from 'react';
import { browserHistory } from 'react-router';

import { SupportBundlesModal } from '@app/redesign/features/universe/universe-actions/support-bundle/list/SupportBundlesModal';
import { ShareBundleModal } from '@app/redesign/features/universe/universe-actions/support-bundle/share/ShareBundleModal';
import { SupportBundle } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';

import { CreatePlatformLogBundleModal } from './CreatePlatformLogBundleModal';
import { PlatformLogBundleToasts } from './PlatformLogBundleToast';
import {
  closePlatformLogBundles,
  forgetPlatformLogBundle,
  usePlatformLogBundles
} from './platformLogBundlesStore';

/**
 * The Platform Log Bundles list and everything reached from it. Mounted once for the whole
 * signed-in app, so the toast doesn't depend on the page the user is on; open the list with
 * `openPlatformLogBundles`.
 */
export const PlatformLogBundles = () => {
  const { isListOpen } = usePlatformLogBundles();
  const [isCreating, setIsCreating] = useState(false);
  const [bundleToShare, setBundleToShare] = useState<SupportBundle | null>(null);

  useEffect(() => {
    let { pathname } = window.location;
    const stopListening = browserHistory.listen((location) => {
      if (location.pathname === pathname) {
        return;
      }
      pathname = location.pathname;
      closePlatformLogBundles();
      setIsCreating(false);
      setBundleToShare(null);
    });
    return () => {
      stopListening();
      // The open state outlives this component, which unmounts when the session ends.
      closePlatformLogBundles();
    };
  }, []);

  return (
    <>
      {isListOpen && (
        <SupportBundlesModal
          universeUuid={null}
          onClose={closePlatformLogBundles}
          onCreateBundle={() => setIsCreating(true)}
          onShareBundle={(bundle) => {
            setBundleToShare(bundle);
            forgetPlatformLogBundle(bundle.info?.uuid ?? '');
          }}
          onBundleDeleted={forgetPlatformLogBundle}
        />
      )}
      <CreatePlatformLogBundleModal
        open={isCreating}
        onClose={() => setIsCreating(false)}
        // The toast takes over from the list.
        onCreated={closePlatformLogBundles}
      />
      <ShareBundleModal
        universeUuid={null}
        bundle={bundleToShare}
        onClose={() => setBundleToShare(null)}
      />
      <PlatformLogBundleToasts onShareBundle={setBundleToShare} />
    </>
  );
};
