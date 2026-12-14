This folder contains mustache template files used for generating the Yugaware
server Play Framework Controllers and models. These are slightly modified from
the original source found here:
https://github.com/OpenAPITools/openapi-generator/tree/v7.17.0/modules/openapi-generator/src/main/resources/JavaPlayFramework.
The changes made to each file is documented in place in the respective files.

The YB vendor extensions are documented here.

1. x-yba-api-visibility and x-yba-api-since
Valid values for x-yba-api-visibility are preview, deprecated and internal (same as the existing
annotation @YbaApi(visibility='xxx')). The x-yba-api-visibility property can be set at various
levels of the openapi spec - entire path (covers routes), entire schema (covers models for request
and response), or properties within schema (covers individual properties of models).

Internal APIs

Whenever the API visibility is marked with x-yba-api-visibility: internal, these parts of the API
are filtered out and only the remaining is written out to src/main/resources/openapi_public.yaml.
This is used as input to generate the public YBA API docs in Stoplight.

Preview APIs

If API is marked with x-yba-api-visibility: preview, it is mandatory to also mark
x-yba-api-since: <yba_version>, for example x-yba-api-since: 2.20.0.0, alongside the visibility.
This is mandated by this script that is run during the sbt build. The script also automatically
generates the corresponding preview warning message to the API description that will show up in
the API docs.

Deprecated APIs

If API is marked with x-yba-api-visibility: deprecated, it is mandatory to also mark
x-yba-api-since: <yba_version>, for example x-yba-api-since: 2.20.0.0, alongside the visibility.
This is mandated by this script that is run during the sbt build. The script also automatically
generates the corresponding deprecation warning message to the API description that will show up
in the API docs.

2. x-yba-api-authz
This property is recognized only on a path element of the openapi spec. The structure of this
object closely follows the @AuthzPath annotation that is applied on v1 controller methods.
The controller class gets generated with the @AuthzPath annotation:

For a complete example:

x-yba-api-authz:
  - requiredPermission:
      resourceType: universe
      action: UPDATE
    resourceLocation:
      path: universes
      sourceType: endpoint
      dbClass: com.yugabyte.yw.models.Backup.class
      identifier: backups
      columnName: backup_uuid
    checkOnlyPermission: true

generates this annotation for the method in the controller class:

@AuthzPath({
  @RequiredPermissionOnResource(
      requiredPermission =
          @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
      resourceLocation = @Resource(path = Util.UNIVERSES,
        sourceType = SourceType.ENDPOINT,
        dbClass = com.yugabyte.yw.models.Backup.class,
        identifier = "backups",
        columnName = "backup_uuid"),
      checkOnlyPermission = true)
})

Since this is a mandatory property for a path, if the API does not require Authz permissions, then
specify this:

x-yba-api-authz:
  noAuthz: true

3. x-yba-api-audit
It is mandatory to add this to a path. To explicitly skip audit logging for an API, add this:
x-yba-api-audit:
  noAudit: true

When specified, the corresponding ControllerImpInterface method will have an auditService call to
register a audit entry. The parameters required for this call can be specified as shown below.
Example:
    x-yba-api-audit:
      auditTargetType: Universe
      auditTargetId: uniUUID.toString()
      auditActionType: UpgradeGFlags
      taskUuid: obj.getTaskUuid()
      additionalDetails: true
Description:
    x-yba-api-audit:
      auditTargetType: Should be set to one of com.yugabyte.yw.models.Audit.TargetType enum values.
      auditTargetId: String typed ID of the audit target. Can use contextual variables to set this.
      auditActionType: Should be set to one of com.yugabyte.yw.models.Audit.ActionType enum values.
      taskUuid: String typed ID of the async task. Can use contextual variables to set this.
      additionalDetails: Adding this property generates the GFlags additionalDetails to be logged.
          Can be omitted.

4. x-yba-api-multipart (at operation level)
This is a boolean extension used to trigger the code generation flow for multipart form data manually.
Added this because code generation in multipart form data was not being triggered automatically based
on the yamls.

Example:
x-yba-api-multipart: true

5. x-yba-file-setter (at requestBody level)
This is a string extension to generate the setter for files in multipart form data. Added because the
field was not accessible in the newApiController.mustache as codegen params. This extension is only 
used in multipart form data code generation.

Example:
      x-yba-file-setter: DownloadedSpecFile

6. x-yba-file-name (at requestBody level)
(String) Similar reason for its addition as 5 (x-yba-file-setter). Used for the file name to be used in 
getFile method for multipart form data.

Example:
      x-yba-file-name: downloaded_spec_file

7. x-java-type (at property level)
This is a string used to specify the data type of fields in mustache files manually. 
Reason for addition: Since the default data type for "type: string and format: binary" (default for files,
to be specified in schema yamls) is InputStream, which is unreliable for large files (Attach Detach spec 
file is ~60MB in size). A TODO item is to look into how InputStream works and why it gives a 
java.nio.channels.ClosedChannelException (HTTP 500 error) for large files. The probable cause is that by 
the time the flow reaches the handler, Play Framework closes the InputStream channel.

Example: 
                x-java-type: Http.MultipartFormData.FilePart<TemporaryFile>

8. x-data-container and x-data-item (at schema / model level, together)
These are recognized only on a component schema that should be generated as a thin Java subclass of an
existing generic container superclass (e.g. a page).

Both must be present on a schema that uses them; this is validated by a Redocly plugin.

Example (thin split sources — only vendor keys and optional x-data-entities-description):

  type: object
  x-data-container: PaginationResp
  x-data-item: KmsConfiguration

Thin PagedResp sources declare x-data-container / x-data-item (and optional x-data-entities-description) only;
openapi/redocly.yaml loads a preprocessor plugin (plugins/x-data-container-expand.cjs) that injects
allOf + properties.entities $refs in memory during `redocly bundle`, so split YAML is never patched on disk.

9. x-yba-api-stream-response (at operation level)
Boolean, valid only on an operation whose success response is binary. It makes the generated Go
client hand the response body back to the caller unread instead of buffering it, so on a JSON
operation it would drop the response model from the client signature altogether.
scripts/openapi_process_vendor_ext.py rejects it on a non-binary operation.

The streaming contract also reaches the Stoplight docs and the Java and Python clients, so
describe it in the operation's "description" in the spec too, not only in these READMEs.

Consumed only by the Go client templates - see client/go/templates/README.txt for the generated
signature and the caller's obligation to close the body.

Example:
x-yba-api-stream-response: true

10. x-yba-api-block-operator-resource (at operation level)
Adds @BlockOperatorResource to the generated controller method so requests for resources owned by
the Kubernetes operator are rejected before request-body parsing. Valid values are universe and
provider.

Example:
x-yba-api-block-operator-resource: universe

11. x-yba-api-conditional-get
Optional. When present on a GET operation, the generated Play controller method is annotated with
@ConditionalGet so HTTP conditional GET (If-None-Match → 304) runs via ConditionalGetAction after
auth/RBAC and before the Imp body is built.

Example:

x-yba-api-conditional-get:
  provider: com.yugabyte.yw.common.http.conditional.UniverseRevisionProvider
  resourcePathSegment: universes

generates:

@ConditionalGet(
    value = com.yugabyte.yw.common.http.conditional.UniverseRevisionProvider.class,
    resourcePathSegment = "universes")

provider: Fully-qualified ResourceRevisionProvider implementation (required).
resourcePathSegment: Path segment before the resource UUID (optional; defaults to "universes" on the
  annotation if omitted).

Gating by yb.api.conditional_get.enabled is handled inside ConditionalGetAction.

12. x-yba-api-idempotent
Optional, boolean. When true on a mutating, authenticated operation, the generated
*ImpInterface.<operationId>Http method runs the operation through
IdempotencyService (ApiControllerUtils.idempotent), which honours the Idempotency-Key request
header: a successful response is stored and replayed to retries with the same key, a concurrent
retry gets 409 and a key reused for a different request gets 422. See IdempotencyService.

Example:

x-yba-api-idempotent: true

openapi_process_vendor_ext.py expands it in the bundled openapi.yaml: it adds the Idempotency-Key
header parameter (components/parameters/IdempotencyKey.yaml), so that generated clients can send
the key, and documents the 409 and 422 responses. Don't declare the parameter on the operation
yourself; the script rejects that. The parameter carries "x-yba-api-idempotency-key: true", which
keeps it out of the generated server method signatures: the controller implementation never sees
it.

If the operation submits a task, the first task it submits without an explicit UUID gets the UUID
derived from the key (IdempotencyService.taskUuidFor, picked up in Commissioner.submit), so that
clients can follow it without the response. A retry that finds the task started (it has a
CustomerTask, or hasn't failed) gets 409 pointing at it, and at its newest retry if YBA retried it
after a restart, instead of running the operation twice. Only a task that failed while being
submitted lets the retry run again.

Do not mark an operation whose response carries a secret (a generated API token, a private key):
the response is stored as is for the retention period (yb.api.idempotency.retention), and a stored
secret would defeat YBA's hash-only storage of credentials.

13. x-yba-no-request-body
Optional, boolean, on an operation. When true, it exempts a POST operation from the openapi_lint.yaml
rule that requires a requestBody, for an action that takes no input (such as pausing a backup
schedule), instead of a body schema with no properties. It has no other effect:
openapi_process_vendor_ext.py and the templates ignore it, and it is copied into
openapi_public.yaml as is.

Example:

x-yba-no-request-body: true

13. x-yba-api-added-optional-param (at parameter level)
Optional, boolean. Mark an optional parameter added to an operation that has already shipped. The
generated Java client (openapi_templates/clients/v2/libraries/jersey2/api.mustache) then keeps the
operation's previous methods, <operationId> and <operationId>WithHttpInfo without the parameter,
as overloads that send it as null, so existing callers still compile. The template emits one overload per marked parameter, so an
operation may have only one, and it must not be the operation's first parameter.

Example (components/parameters/RunOnlyPrechecks.yaml):

x-yba-api-added-optional-param: true

14. x-yba-api-audit-param (at parameter level)
Optional, boolean. Records a query parameter in the audit entry of an operation that has
x-yba-api-audit. The audit payload is otherwise only the request body, and the audited API call
is the path without the query string. The generated code adds the parameter's value under
"query_params" in the payload (ApiControllerUtils.withAuditParam). A null or false value is left
out, so a boolean flag appears only when it is turned on. Don't
mark a parameter that carries a secret: the payload is redacted only for the paths in
RedactingService.SECRET_PATHS_FOR_LOGS.

Example (components/parameters/RunOnlyPrechecks.yaml):

x-yba-api-audit-param: true
