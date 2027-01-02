// Netlify Function adapter. Serves the shared handler at /retrieve.

import { handleKapaRetrieve } from './_kapa-retrieve.mjs';

export default async (request) =>
  handleKapaRetrieve(request.method, new URL(request.url).searchParams.get('q'), {
    KAPA_API_KEY: process.env.KAPA_API_KEY,
    KAPA_PROJECT_ID: process.env.KAPA_PROJECT_ID,
    KAPA_RETRIEVE_INTEGRATION_ID: process.env.KAPA_RETRIEVE_INTEGRATION_ID,
    KAPA_SOURCE_GROUP_IDS: process.env.KAPA_SOURCE_GROUP_IDS,
  });

export const config = {
  path: '/retrieve',
  // The endpoint has no authentication, and every call counts against the
  // Kapa team's Retrieval quota, which docs.mekodata.ai shares.
  // Netlify answers 429 itself once a caller is over the limit.
  rateLimit: {
    windowLimit: 20,
    windowSize: 60,
    aggregateBy: ['ip', 'domain'],
  },
};
