// Shared handler for GET /retrieve, the public endpoint agents use to query
// these docs (https://docs.kapa.ai/retrieval/guides/agent-discoverable-retrieval).
// Used by the Netlify Function in kapa-retrieve.mjs.
//
// The endpoint takes no credentials, so it holds the Kapa API key itself and
// forwards the question to Kapa's Retrieval endpoint. Kapa's JSON array of
// {source_url, content} and its status code pass through unchanged.

const KAPA_BASE = 'https://api.kapa.ai/query/v1';
const MAX_QUERY_CHARS = 1000;

const HEADERS = {
  'Content-Type': 'application/json',
  'Cache-Control': 'no-store',
  'Access-Control-Allow-Origin': '*',
  'Access-Control-Allow-Methods': 'GET, OPTIONS',
};

function json(body, status, extra = {}) {
  return new Response(JSON.stringify(body), { status, headers: { ...HEADERS, ...extra } });
}

/**
 * @param {string} method HTTP method of the incoming request.
 * @param {string|null} q The question, from the `q` query parameter.
 * @param {{ KAPA_API_KEY?: string, KAPA_PROJECT_ID?: string, KAPA_RETRIEVE_INTEGRATION_ID?: string, KAPA_SOURCE_GROUP_IDS?: string }} env
 * @param {typeof fetch} [fetchImpl]
 * @returns {Promise<Response>}
 */
export async function handleKapaRetrieve(method, q, env, fetchImpl = fetch) {
  if (method === 'OPTIONS') {
    return new Response(null, { status: 204, headers: HEADERS });
  }
  if (method !== 'GET' && method !== 'HEAD') {
    return json({ error: 'Use GET.' }, 405, { Allow: 'GET, OPTIONS' });
  }

  // The Kapa project also holds the Meko sources. A public endpoint with
  // no source group would search all of them, so refuse to serve rather than
  // fall back to the whole project.
  const sourceGroups = (env.KAPA_SOURCE_GROUP_IDS || '')
    .split(',')
    .map((s) => s.trim())
    .filter(Boolean);
  if (
    !env.KAPA_API_KEY ||
    !env.KAPA_PROJECT_ID ||
    !env.KAPA_RETRIEVE_INTEGRATION_ID ||
    !sourceGroups.length
  ) {
    return json({ error: 'Retrieval endpoint is not configured.' }, 500);
  }

  const query = (q || '').trim();
  if (!query) {
    return json(
      { error: 'Pass the question as the q query parameter, e.g. ?q=How+do+I+create+a+table' },
      400,
    );
  }
  if (query.length > MAX_QUERY_CHARS) {
    return json({ error: `Keep the question under ${MAX_QUERY_CHARS} characters.` }, 400);
  }

  let upstream;
  try {
    upstream = await fetchImpl(
      `${KAPA_BASE}/projects/${encodeURIComponent(env.KAPA_PROJECT_ID)}/retrieval/`,
      {
        method: 'POST',
        headers: { 'X-API-KEY': env.KAPA_API_KEY, 'Content-Type': 'application/json' },
        body: JSON.stringify({
          query,
          integration_id: env.KAPA_RETRIEVE_INTEGRATION_ID,
          source_group_ids_include: sourceGroups,
        }),
      },
    );
  } catch (err) {
    return json({ error: `Upstream fetch failed: ${err.message}` }, 502);
  }

  // Kapa's body and status, but not its headers.
  return new Response(method === 'HEAD' ? null : upstream.body, {
    status: upstream.status,
    headers: HEADERS,
  });
}
