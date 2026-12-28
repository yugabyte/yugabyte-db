/** What the empty states' Enable dialogs register the universe for. */
export const PerfMonitoringLevel = {
  BASIC: 'basic',
  ADVANCED: 'advanced'
} as const;
export type PerfMonitoringLevel = (typeof PerfMonitoringLevel)[keyof typeof PerfMonitoringLevel];
