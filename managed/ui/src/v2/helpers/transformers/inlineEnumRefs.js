/**
 * A property declared as `allOf: [{$ref: <enum schema>}]` (to carry a description) makes orval emit
 * `export const XInfoScheme = { ...XScheme }` before XScheme is declared, which throws a TDZ
 * ReferenceError at import time. Replace such properties with the plain $ref.
 */
const isEnumRef = (schemas, ref) => {
  const target = schemas[ref.split('/').pop()];
  return !!target && Array.isArray(target.enum);
};

const unwrap = (node, schemas) => {
  if (Array.isArray(node)) return node.map((n) => unwrap(n, schemas));
  if (!node || typeof node !== 'object') return node;
  if (
    Array.isArray(node.allOf) &&
    node.allOf.length === 1 &&
    typeof node.allOf[0].$ref === 'string' &&
    isEnumRef(schemas, node.allOf[0].$ref)
  ) {
    return { $ref: node.allOf[0].$ref };
  }
  return Object.fromEntries(Object.entries(node).map(([k, v]) => [k, unwrap(v, schemas)]));
};

module.exports = (inputSchema) => {
  const schemas = inputSchema.components?.schemas ?? {};
  return { ...inputSchema, components: { ...inputSchema.components, schemas: unwrap(schemas, schemas) } };
};
