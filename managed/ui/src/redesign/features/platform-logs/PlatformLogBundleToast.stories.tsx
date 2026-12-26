import type { ComponentType } from 'react';
import type { Meta, StoryObj } from '@storybook/react-vite';
import { http, HttpResponse } from 'msw';

import { createSupportBundleMock } from '@app/mocks/mock-data/supportBundleMocks';
import { withStorybookTasksReduxProvider } from '@app/mocks/storybook/storybookTasksRedux';
import { YBToastProvider } from '@app/redesign/features-v2/universe/create-universe/helpers/ToastUtils';
import { SupportBundleStatus } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';

import { PlatformLogBundleToasts } from './PlatformLogBundleToast';
import { trackPlatformLogBundle } from './platformLogBundlesStore';

const withToastProvider = (Story: ComponentType) => (
  <YBToastProvider>
    <Story />
  </YBToastProvider>
);

type BundleStatuses = Record<string, SupportBundleStatus>;

/** Stands in for the create dialog registering the bundles it just submitted. */
const withTrackedBundles = (
  Story: ComponentType,
  { parameters }: { parameters: { bundles?: BundleStatuses } }
) => {
  window.localStorage.setItem('customerId', 'customer-uuid');
  // Bundles left over from another story.
  window.sessionStorage.clear();
  Object.keys(parameters.bundles ?? {}).forEach((bundleUuid) =>
    trackPlatformLogBundle(bundleUuid, 'task-uuid')
  );
  return <Story />;
};

const withBundles = (bundles: BundleStatuses) => ({
  bundles,
  msw: {
    handlers: [
      http.get('*/support-bundles/yba/:bundleUuid', ({ params }) => {
        const bundleUuid = params.bundleUuid as string;
        return HttpResponse.json(
          createSupportBundleMock(bundleUuid, bundles[bundleUuid], { sizeInBytes: 180_000_000 })
        );
      })
    ]
  }
});

const meta = {
  title: 'Admin/PlatformLogBundleToast',
  component: PlatformLogBundleToasts,
  parameters: { layout: 'fullscreen' },
  decorators: [withToastProvider, withStorybookTasksReduxProvider, withTrackedBundles],
  argTypes: { onShareBundle: { action: 'onShareBundle' } },
  args: { onShareBundle: () => {} }
} satisfies Meta<typeof PlatformLogBundleToasts>;

export default meta;
type Story = StoryObj<typeof meta>;

export const Creating: Story = {
  parameters: withBundles({ 'sb-1': SupportBundleStatus.Running })
};

export const Ready: Story = { parameters: withBundles({ 'sb-1': SupportBundleStatus.Success }) };

export const Failed: Story = { parameters: withBundles({ 'sb-1': SupportBundleStatus.Failed }) };

/** Three bundles created one after the other. */
export const Stacked: Story = {
  parameters: withBundles({
    'sb-1': SupportBundleStatus.Failed,
    'sb-2': SupportBundleStatus.Success,
    'sb-3': SupportBundleStatus.Running
  })
};
