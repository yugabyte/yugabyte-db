import { useEffect, useState } from 'react';

const STORAGE_KEY = 'trackedPlatformLogBundles';

export interface TrackedPlatformLogBundle {
  bundleUuid: string;
  taskUuid?: string;
  /** The user closed the progress toast; the result is still announced. */
  isProgressDismissed?: boolean;
}

interface PlatformLogBundlesState {
  isListOpen: boolean;
  /**
   * The bundles this tab created, oldest first, until the user handles their results. Session storage keeps
   * them across a reload, is not shared between tabs, and is cleared on logout.
   */
  tracked: TrackedPlatformLogBundle[];
}

const readTracked = (): TrackedPlatformLogBundle[] => {
  try {
    const stored = JSON.parse(sessionStorage.getItem(STORAGE_KEY) ?? '[]');
    return Array.isArray(stored)
      ? stored.filter((bundle) => typeof bundle?.bundleUuid === 'string')
      : [];
  } catch {
    return [];
  }
};

// The list opens from the top bar, the Admin page and the toast, so this lives at module scope.
let isListOpen = false;
const listeners = new Set<() => void>();
const notify = () => listeners.forEach((listener) => listener());

const read = (): PlatformLogBundlesState => ({ isListOpen, tracked: readTracked() });

const setListOpen = (isOpen: boolean) => {
  isListOpen = isOpen;
  notify();
};
export const openPlatformLogBundles = () => setListOpen(true);
export const closePlatformLogBundles = () => setListOpen(false);

const writeTracked = (tracked: TrackedPlatformLogBundle[]) => {
  sessionStorage.setItem(STORAGE_KEY, JSON.stringify(tracked));
  notify();
};
export const trackPlatformLogBundle = (bundleUuid: string, taskUuid?: string) =>
  writeTracked([...readTracked(), { bundleUuid, taskUuid }]);

export const dismissPlatformLogBundleProgress = (bundleUuid: string) =>
  writeTracked(
    readTracked().map((bundle) =>
      bundle.bundleUuid === bundleUuid ? { ...bundle, isProgressDismissed: true } : bundle
    )
  );

export const forgetPlatformLogBundle = (bundleUuid: string) =>
  writeTracked(readTracked().filter((bundle) => bundle.bundleUuid !== bundleUuid));

export const usePlatformLogBundles = (): PlatformLogBundlesState => {
  const [state, setState] = useState(read);
  useEffect(() => {
    const listener = () => setState(read());
    listeners.add(listener);
    listener();
    return () => {
      listeners.delete(listener);
    };
  }, []);
  return state;
};
