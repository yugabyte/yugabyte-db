/*
 * Regression: the wizard's Next button reads the step through the ref SwitchCreateUniverseSteps
 * exposes. A render-time copy of the step's handle left that ref pointing at the previous handle
 * after the step's own state changed, so the first Next click ran a stale onNext.
 */
import { createRef, forwardRef, useImperativeHandle, useState } from 'react';
import { fireEvent, render, screen } from '@testing-library/react';
import SwitchCreateUniverseSteps from './SwitchCreateUniverseSteps';
import { CreateUniverseContext, CreateUniverseSteps, StepsRef } from './CreateUniverseContext';
import { ResilienceType } from './steps/resilence-regions/dtos';

vi.mock('react-router', () => ({ browserHistory: { push: vi.fn() } }));
vi.mock('@app/redesign/features/rbac/common/RbacApiPermValidator', () => ({
  hasNecessaryPerm: () => true
}));

// The step's handle depends on its own state, like MultiProviderInstanceSettings' `allReady`.
vi.mock('./steps', () => {
  const Step = forwardRef<StepsRef>((_props, ref) => {
    const [ready, setReady] = useState(false);
    useImperativeHandle(ref, () => ({ onNext: () => ready as never, onPrev: () => undefined }), [
      ready
    ]);
    return <button onClick={() => setReady(true)}>make ready</button>;
  });
  const Empty = () => null;
  return {
    DatabaseSettings: Empty,
    GeneralSettings: Empty,
    InstanceSettingsStep: Step,
    NodesAvailability: Empty,
    ResilienceAndRegions: Empty,
    SecuritySettings: Empty,
    OtherAdvancedSettings: Empty,
    ProxySettings: Empty,
    ReviewAndSummary: Empty
  };
});

describe('SwitchCreateUniverseSteps', () => {
  it('calls the step handle as it is now, not as it was at the last render of the wizard', () => {
    const ref = createRef<StepsRef>();
    const context = [
      {
        activeStep: CreateUniverseSteps.INSTANCE,
        resilienceType: ResilienceType.REGULAR,
        generalSettings: undefined
      },
      {}
    ];
    render(
      <CreateUniverseContext.Provider value={context as never}>
        <SwitchCreateUniverseSteps ref={ref} />
      </CreateUniverseContext.Provider>
    );
    expect(ref.current?.onNext()).toBe(false);
    // Only the step re-renders, as after saving instances in the modal.
    fireEvent.click(screen.getByText('make ready'));
    expect(ref.current?.onNext()).toBe(true);
  });
});
