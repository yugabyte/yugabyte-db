/**
 * Input transformers applied, in order, to the OpenAPI spec before orval generates the client.
 */
const makeCUUIDOptional = require('./makeCUUIDOptional');
const inlineEnumAllOf = require('./inlineEnumAllOf');

module.exports = (inputSchema) => [inlineEnumAllOf, makeCUUIDOptional]
  .reduce((schema, transform) => transform(schema), inputSchema);
