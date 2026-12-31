/**
 * Replace `allOf: [{ $ref: <enum schema> }]` with a plain `$ref`.
 *
 * The spec wraps an enum $ref in a single-element allOf so that the property can carry its own
 * description, default or readOnly (OpenAPI 3.0 ignores siblings of $ref). For such a property
 * orval generates a copy of the enum, `export const <Parent><Prop> = { ...<Enum> }`, and emits it
 * wherever the parent schema is, which can be before `<Enum>` is declared. Loading the module
 * then throws "can't access lexical declaration '<Enum>' before initialization" and the UI does
 * not render. With a plain $ref, orval uses the enum type directly.
 */
const ENUM_REF_PREFIX = '#/components/schemas/';

module.exports = (inputSchema) => {
  const schemas = inputSchema.components?.schemas ?? {};
  const isEnumRef = (node) => {
    if (!node || typeof node.$ref !== 'string' || !node.$ref.startsWith(ENUM_REF_PREFIX)) {
      return false;
    }
    return Array.isArray(schemas[node.$ref.slice(ENUM_REF_PREFIX.length)]?.enum);
  };
  const walk = (node) => {
    if (Array.isArray(node)) {
      return node.map(walk);
    }
    if (!node || typeof node !== 'object') {
      return node;
    }
    if (Array.isArray(node.allOf) && node.allOf.length === 1 && isEnumRef(node.allOf[0])) {
      const { allOf, ...rest } = node;
      return { ...rest, $ref: allOf[0].$ref };
    }
    return Object.fromEntries(Object.entries(node).map(([key, value]) => [key, walk(value)]));
  };
  return walk(inputSchema);
};
