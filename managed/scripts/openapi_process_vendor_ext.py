import yaml
import copy
import logging

'''
This script handles the x-yba-api-* vendor extensions.
See yugabyte-db/managed/src/main/resources/openapi_templates/server/README.txt for more details.

Every x-yba-api-* key in the spec is validated against X_YBA_API_EXTENSIONS below. Nothing
downstream rejects an unknown extension: the templates that consume these simply do not match on
the name and fall back to their default behaviour, so without this check a typo is silent.

For parts of the API marked with "x-yba-api-visibility: internal" this script filters out those
parts and generates a public version openapi_public.yaml spec that is used for Stoplight
documentation.

For parts of the API marked with "x-yba-api-visibility: preview" this script ensures:
1. there is also a corresponding "x-yba-api-since: <yba-version>" at the same level
2. generates the message "WARNING: This is a preview API that could change" in the description

For parts of the API marked with "x-yba-api-visibility: deprecated" this script ensures:
1. there is also a corresponding "x-yba-api-since: <yba-version>" at the same level
2. generates the message "<b style=\"color:#ff0000\">Deprecated since YBA version 2.20.0.</b>" in
   the description
3. generates "deprecated : true" if this marker is on a path

For operations marked with "x-yba-api-stream-response: true" this script ensures the operation has
a binary success response, since the extension makes the generated client hand back the raw HTTP
response instead of a decoded model.

For operations marked with "x-yba-api-accepted: true" this script ensures the operation's success
response is a 202 and not a 200, since the extension makes the generated controller answer 202.

For operations marked with "x-yba-api-idempotent: true" this script adds the Idempotency-Key
header parameter (components/parameters/IdempotencyKey.yaml, the source of truth for it), and the
409 and 422 it can cause, to the operation's own descriptions of those codes if it has them, and writes the result back to openapi.yaml, which the server and
client generators read. The parameter carries "x-yba-api-idempotency-key: true", which keeps it out
of the generated server signatures. The operation must be a mutating, authenticated one, and no
operation may declare the parameter itself.

TODO: Also handle validation of date-time type is of RFC3339 format.
'''

# Globals
OPENAPI_YML_PATH = "../src/main/resources/openapi.yaml"
OPENAPI_PUBLIC_YML_PATH = "../src/main/resources/openapi_public.yaml"
X_YBA_API_VISIBILITY = "x-yba-api-visibility"
X_YBA_API_VISIBILITY_INTERNAL = "internal"
X_YBA_API_VISIBILITY_DEPRECATED = "deprecated"
X_YBA_API_VISIBILITY_PREVIEW = "preview"
X_YBA_API_SINCE = "x-yba-api-since"
X_YBA_API_AUDIT = "x-yba-api-audit"
X_YBA_API_AUTHZ = "x-yba-api-authz"
X_YBA_API_BLOCK_OPERATOR_RESOURCE = "x-yba-api-block-operator-resource"
X_YBA_API_MULTIPART = "x-yba-api-multipart"
X_YBA_API_STREAM_RESPONSE = "x-yba-api-stream-response"
X_YBA_API_CONDITIONAL_GET = "x-yba-api-conditional-get"
X_YBA_API_IDEMPOTENT = "x-yba-api-idempotent"
X_YBA_API_IDEMPOTENCY_KEY = "x-yba-api-idempotency-key"
X_YBA_API_ACCEPTED = "x-yba-api-accepted"
# The header parameter x-yba-api-idempotent expands to, and what it adds to the responses.
IDEMPOTENCY_KEY_PARAM_PATH = ("../src/main/resources/openapi/components/parameters/"
                              "IdempotencyKey.yaml")
IDEMPOTENCY_KEY_PARAM_NAME = "IdempotencyKey"
IDEMPOTENCY_CONFLICT_DESC = ("Also returned while a request with the same Idempotency-Key is"
                             " still in progress.")
IDEMPOTENCY_MISMATCH_DESC = "The Idempotency-Key was already used for a different request"
X_YBA_API_PREFIX = "x-yba-api-"
# Every vendor extension understood by the openapi server and client templates. A new extension
# must be added here, otherwise validate_vendor_ext_names() rejects the spec that uses it.
X_YBA_API_EXTENSIONS = frozenset([
    X_YBA_API_VISIBILITY,
    X_YBA_API_SINCE,
    X_YBA_API_AUDIT,
    X_YBA_API_AUTHZ,
    X_YBA_API_BLOCK_OPERATOR_RESOURCE,
    X_YBA_API_MULTIPART,
    X_YBA_API_STREAM_RESPONSE,
    X_YBA_API_CONDITIONAL_GET,
    X_YBA_API_IDEMPOTENT,
    X_YBA_API_IDEMPOTENCY_KEY,
    X_YBA_API_ACCEPTED,
])
DEPRECATED_MSG_FMT = "<b style=\"color:#ff0000\">Deprecated since YBA version {}.</b></p>"
PREVIEW_MSG_FMT = ("<b style=\"color:#FFA500\">WARNING: This is a preview API in YBA version {}"
                   " that could change.</b></p>")
http_methods = ["get", "post", "put", "patch", "delete", "options", "head", "trace"]
global_openapi_dict = {}
global_tag_list = []
global_component_list = []
global_path_list = []


# Loads global openapi.yml file and reads sections
def load_global_file():
    global global_openapi_dict
    global global_tag_list
    global global_component_list
    global global_path_list
    with open(OPENAPI_YML_PATH) as file:
        global_openapi_dict.update(yaml.safe_load(file))
        global_tag_list = copy.deepcopy(global_openapi_dict["tags"])
        global_component_list = copy.deepcopy(global_openapi_dict["components"])
        global_path_list = copy.deepcopy(global_openapi_dict["paths"])


# Remove any paths marked with x-yba-api-visibility: "internal"
def remove_internal_paths():
    global global_path_list
    paths_to_remove = []
    for path, path_details in global_path_list.items():
        methods_to_remove = []
        for method, method_details in path_details.items():
            if method not in http_methods:
                continue
            if is_internal(method_details):
                # collect method to remove
                methods_to_remove.append(method)
        # remove the internal methods
        for method in methods_to_remove:
            path_details.pop(method)
            logger.debug("Removed internal path " + method + " " + path)
        # remove entire path if no visible methods are remaining
        if not set(path_details.keys()).intersection(set(http_methods)):
            paths_to_remove.append(path)

    for path in paths_to_remove:
        global_path_list.pop(path)

    # Update the global_openapi_dict with the removed path
    global_openapi_dict["paths"] = global_path_list


# Remove schemas and properties marked with x-yba-api-visibility: "internal"
def remove_internal_schemas_and_properties():
    global global_component_list
    schemas_to_remove = []
    for schema_name, schema in global_component_list["schemas"].items():
        if is_internal(schema):
            schemas_to_remove.append(schema_name)
            continue
        props_to_remove = []
        if "properties" in schema:
            for prop_name, prop in schema["properties"].items():
                if is_internal(prop):
                    props_to_remove.append(prop_name)
        elif "allOf" in schema:
            allOf_to_remove = []
            for ii, entry in enumerate(schema["allOf"]):
                allOf_remove_props = []
                for prop_name, prop in entry.get("properties", {}).items():
                    if is_internal(prop):
                        allOf_remove_props.append(prop_name)
                for p in allOf_remove_props:
                    entry.get("properties", {}).pop(p)
                    logger.debug("removed allOf property " + p)
                if "properties" in entry and entry["properties"] is None:
                    allOf_to_remove.append(ii)
            for allOf_remove in allOf_to_remove[::-1]:
                schema["allOf"].pop(allOf_remove)
            if len(schema["allOf"]) == 0:
                schemas_to_remove = schema_name
                logger.debug("allOf: removed internal schema " + schema_name)
            continue

        # remove internal properties
        for prop_name in props_to_remove:
            schema["properties"].pop(prop_name)
            logger.debug("Removed internal property " + prop_name + " from " + schema_name)
        # remove entire schema if no visible properties are remaining
        if "properties" in schema and schema["properties"] is None:
            schemas_to_remove.append(schema_name)
            logger.debug("Removed internal schema " + schema_name)

    # remove internal schemas
    for schema_name in schemas_to_remove:
        global_component_list["schemas"].pop(schema_name)
        logger.debug("Removed internal schema " + schema_name)
    # Update the global_openapi_dict with the removed components
    global_openapi_dict["components"] = global_component_list


# Remove responses marked with x-yba-api-visibility: "internal"
def remove_internal_response():
    global global_component_list
    responses_to_remove = []
    for response_name, response in global_component_list['responses'].items():
        if is_internal(response):
            responses_to_remove.append(response_name)

    # remove internal responses
    for response_name in responses_to_remove:
        global_component_list["responses"].pop(response_name)
        logger.debug("Removed internal response " + response_name)
    # Update the global_openapi_dict with the removed components
    global_openapi_dict["components"] = global_component_list


# Remove request bodies marked with x-yba-api-visibility: "internal"
def remove_internal_request_bodies():
    global global_component_list
    request_bodies_to_remove = []
    for request_body_name, request_bodies in global_component_list['requestBodies'].items():
        if is_internal(request_bodies):
            request_bodies_to_remove.append(request_body_name)

    # remove internal request bodies
    for request_body_name in request_bodies_to_remove:
        global_component_list["requestBodies"].pop(request_body_name)
        logger.debug("Removed internal response " + request_body_name)
    # Update the global_openapi_dict with the removed components
    global_openapi_dict["components"] = global_component_list


# Remove components marked with x-yba-api-visibility: "internal"
def remove_internal_components():
    logger.info("Removing paths that are marked 'x-yba-api-visibility: internal'")
    remove_internal_paths()
    logger.info("Removing schemas and properties that are marked 'x-yba-api-visibility: internal'")
    remove_internal_schemas_and_properties()
    logger.info("Removing responses that are marked 'x-yba-api-visibility: internal'")
    remove_internal_response()
    logger.info("Removing request bodies that are marked 'x-yba-api-visibility: internal'")
    remove_internal_request_bodies()


# For paths marked with "x-yba-api-visibility: deprecated" or "preview" this method ensures:
# 1. there is also a corresponding "x-yba-api-since: <yba-version>" at the same level
# 2. generates the deprecation message "<b style=\"color:#ff0000\">Deprecated since YBA version
#    2.20.0.</b>" in the description of deprecated paths.
# 3. generates the preview message "WARNING: This is a preview API in YBA version 2.20.0.0 that
#    could change." in the description of preview paths.
# 4. generates "deprecated : true" for this path for deprecated paths.
def process_visibility_in_paths():
    global global_path_list
    errMsgs = []
    for path, path_details in global_path_list.items():
        for method, method_details in path_details.items():
            if method not in http_methods:
                continue
            if not has_visibility_defined(method_details):
                errMsgs.append(X_YBA_API_VISIBILITY + " mandatory property is missing in " +
                               method + " method of " + path)
            for visibility in [X_YBA_API_VISIBILITY_PREVIEW, X_YBA_API_VISIBILITY_DEPRECATED]:
                if has_visibility(method_details, visibility):
                    if X_YBA_API_SINCE not in method_details:
                        errMsgs.append(X_YBA_API_SINCE + ": is missing in " + method +
                                       " method of " + path)
                        continue
                    # add visibility message to description
                    add_visibility_desc(method_details, visibility)

    # raise error if paths missing X_YBA_API_VISIBILITY or X_YBA_API_SINCE
    if errMsgs:
        raise Exception(", ".join(errMsgs))
    # Update the global_openapi_dict with the updated paths
    global_openapi_dict["paths"] = global_path_list


# For schema and properties marked with "x-yba-api-visibility: deprecated" this method ensures:
# 1. there is also a corresponding "x-yba-api-since: <yba-version>" at the same level
# 2. generates the message "<b style=\"color:#ff0000\">Deprecated since YBA version 2.20.0.</b>" in
#    the description
def process_visibility_in_schemas_and_properties():
    global global_component_list
    schemas_with_errors = []
    props_with_errors = []
    for schema_name, schema in global_component_list["schemas"].items():
        for visibility in [X_YBA_API_VISIBILITY_PREVIEW, X_YBA_API_VISIBILITY_DEPRECATED]:
            if has_visibility(schema, visibility):
                if X_YBA_API_SINCE not in schema:
                    schemas_with_errors.append(schema_name)
                    continue
                add_visibility_desc(schema, visibility)

            # process properties
            if "properties" in schema:
                for prop_name, prop in schema["properties"].items():
                    if has_visibility(prop, visibility):
                        if X_YBA_API_SINCE not in prop:
                            props_with_errors.append((prop_name, schema_name))
                            continue
                        add_visibility_desc(prop, visibility)

            global_component_list["schemas"][schema_name] = schema

    # raise error for schemas missing X_YBA_API_SINCE
    if schemas_with_errors or props_with_errors:
        errMsgs = []
        for schema_name in schemas_with_errors:
            errMsgs.append(X_YBA_API_SINCE + ": is missing in schema " + schema_name)
        for (prop_name, schema_name) in props_with_errors:
            errMsgs.append(X_YBA_API_SINCE + ": is missing in property '" + prop_name
                           + "' of schema " + schema_name)
        raise Exception(", ".join(errMsgs))

    # Update the global_openapi_dict with the removed components
    global_openapi_dict["components"] = global_component_list


# Make it mandatory to specify x-yba-api-authz and x-yba-api-audit in every operation
def process_audit_authz_in_paths():
    global global_path_list
    errMsgs = []
    for path, path_details in global_path_list.items():
        for method, method_details in path_details.items():
            if method not in http_methods:
                continue
            if X_YBA_API_AUDIT not in method_details:
                errMsgs.append(X_YBA_API_AUDIT + " mandatory property is missing in " + method +
                               " method of path " + path)
            if X_YBA_API_AUTHZ not in method_details:
                errMsgs.append(X_YBA_API_AUTHZ + " mandatory property is missing in " + method +
                               " method of path " + path)
    if errMsgs:
        raise Exception(", ".join(errMsgs))


# Rejects any x-yba-api-* key that is not a registered extension. Walks the whole document and
# not just the paths, since these extensions are also valid on schemas, properties, responses and
# request bodies.
def validate_vendor_ext_names():
    unknown_keys = set()

    def collect_unknown(node):
        if isinstance(node, dict):
            for key, value in node.items():
                if (isinstance(key, str) and key.startswith(X_YBA_API_PREFIX)
                        and key not in X_YBA_API_EXTENSIONS):
                    unknown_keys.add(key)
                collect_unknown(value)
        elif isinstance(node, list):
            for entry in node:
                collect_unknown(entry)

    collect_unknown(global_openapi_dict)
    if unknown_keys:
        raise Exception("Unrecognised vendor extension(s) " + ", ".join(sorted(unknown_keys)) +
                        ": correct the spelling, or register the extension in "
                        "X_YBA_API_EXTENSIONS if it is new")


# Validates x-yba-api-stream-response, which makes the generated client return the raw HTTP
# response and leave the body for the caller to read and close. That removes the response model
# from the generated signature, so an operation carrying it must actually serve a binary payload.
# The check is one-directional on purpose: a binary operation may keep the default buffering
# behaviour, and some do.
def process_stream_response_in_paths():
    errMsgs = []
    for path, path_details in global_path_list.items():
        for method, method_details in path_details.items():
            if method not in http_methods:
                continue
            if X_YBA_API_STREAM_RESPONSE not in method_details:
                continue
            stream_response = method_details[X_YBA_API_STREAM_RESPONSE]
            if not isinstance(stream_response, bool):
                errMsgs.append(X_YBA_API_STREAM_RESPONSE + " must be a boolean in " + method +
                               " method of path " + path)
            elif stream_response and not has_binary_success_response(method_details):
                errMsgs.append(X_YBA_API_STREAM_RESPONSE + " is set in " + method + " method of"
                               " path " + path + " which has no binary success response")
    if errMsgs:
        raise Exception(", ".join(errMsgs))


# Validates x-yba-api-accepted, which makes the generated controller answer 202 instead of 200.
def process_accepted_in_paths():
    errMsgs = []
    for path, path_details in global_path_list.items():
        for method, method_details in path_details.items():
            if method not in http_methods or X_YBA_API_ACCEPTED not in method_details:
                continue
            accepted = method_details[X_YBA_API_ACCEPTED]
            location = method + " method of path " + path
            responses = method_details.get("responses", {})
            if not isinstance(accepted, bool):
                errMsgs.append(X_YBA_API_ACCEPTED + " must be a boolean in " + location)
            elif accepted and ("202" not in responses or "200" in responses):
                errMsgs.append(X_YBA_API_ACCEPTED + " is set in " + location +
                               ", which must have a 202 response and no 200")
            elif accepted and not has_json_body(responses["202"]):
                # The template answers 202 only for a JSON body: with none, or a file, it
                # answers 200 whatever the spec says.
                errMsgs.append(X_YBA_API_ACCEPTED + " is set in " + location +
                               ", whose 202 response must have a JSON body")
    if errMsgs:
        raise Exception(", ".join(errMsgs))


# Expands x-yba-api-idempotent, see the module docstring. Works on global_openapi_dict, which it
# then writes back to openapi.yaml for the server and client generators, and refreshes the copies
# the later steps work on.
def expand_idempotent_operations():
    global global_tag_list, global_component_list, global_path_list
    with open(IDEMPOTENCY_KEY_PARAM_PATH) as file:
        key_param = yaml.safe_load(file)
    key_param_ref = {"$ref": "#/components/parameters/" + IDEMPOTENCY_KEY_PARAM_NAME}
    errMsgs = []
    expanded = False
    for path, path_details in global_openapi_dict["paths"].items():
        path_params = path_details.get("parameters", [])
        for method, method_details in path_details.items():
            if method not in http_methods:
                continue
            idempotent = method_details.get(X_YBA_API_IDEMPOTENT, False)
            location = method + " method of path " + path
            if not isinstance(idempotent, bool):
                errMsgs.append(X_YBA_API_IDEMPOTENT + " must be a boolean in " + location)
                continue
            params = method_details.get("parameters", [])
            declared = [param for param in path_params + params
                        if param != key_param_ref
                        and (resolve_ref(param).get(X_YBA_API_IDEMPOTENCY_KEY) is True
                             or str(resolve_ref(param).get("name", "")).upper()
                             == key_param["name"].upper())]
            if declared:
                errMsgs.append(location + " declares the " + key_param["name"] +
                               " parameter itself: set " + X_YBA_API_IDEMPOTENT + ": true instead")
            if not idempotent:
                continue
            if method in ["get", "head", "options", "trace"]:
                errMsgs.append(X_YBA_API_IDEMPOTENT + " is set on " + location +
                               ", which is not a mutating operation")
            if not method_details.get("security"):
                errMsgs.append(X_YBA_API_IDEMPOTENT + " is set on " + location +
                               ", which is not authenticated: keys are scoped per customer")
            # Running twice over the same file must not add the parameter twice.
            if key_param_ref not in params:
                method_details["parameters"] = params + [key_param_ref]
            responses = method_details.setdefault("responses", {})
            conflict = responses.setdefault("409", {"description": "Conflict"})
            if IDEMPOTENCY_CONFLICT_DESC not in conflict.get("description", ""):
                conflict["description"] = (conflict.get("description", "").rstrip(". ") +
                                           ". " + IDEMPOTENCY_CONFLICT_DESC)
            mismatch = responses.setdefault("422", {"description": IDEMPOTENCY_MISMATCH_DESC})
            if IDEMPOTENCY_MISMATCH_DESC not in mismatch.get("description", ""):
                mismatch["description"] = (mismatch.get("description", "").rstrip(". ") +
                                           ". " + IDEMPOTENCY_MISMATCH_DESC)
            expanded = True
    if errMsgs:
        raise Exception(", ".join(errMsgs))
    if not expanded:
        return
    global_openapi_dict.setdefault("components", {}).setdefault("parameters", {})[
        IDEMPOTENCY_KEY_PARAM_NAME] = key_param
    with open(OPENAPI_YML_PATH, 'w') as file:
        yaml.dump(global_openapi_dict, file, allow_unicode=True, sort_keys=False)
    global_tag_list = copy.deepcopy(global_openapi_dict["tags"])
    global_component_list = copy.deepcopy(global_openapi_dict["components"])
    global_path_list = copy.deepcopy(global_openapi_dict["paths"])


# resolves a local "#/components/..." reference of the bundled spec
def resolve_ref(obj):
    ref = obj.get("$ref") if isinstance(obj, dict) else None
    if not ref:
        return obj
    node = global_openapi_dict
    for part in ref.lstrip("#/").split("/"):
        node = node[part]
    return resolve_ref(node)


# checks that a response has a JSON body that isn't a binary payload
def has_json_body(response):
    json_content = resolve_ref(response).get("content", {}).get("application/json")
    return (isinstance(json_content, dict) and
            resolve_ref(json_content.get("schema", {})).get("format") != "binary")


# checks if any success response of this operation returns a binary payload
def has_binary_success_response(method_details):
    for status_code, response in method_details.get("responses", {}).items():
        if not str(status_code).startswith("2"):
            continue
        for content in response.get("content", {}).values():
            if content.get("schema", {}).get("format") == "binary":
                return True
    return False


def generate_openapi_public_file():
    global global_openapi_dict

    with open(r'{0}'.format(OPENAPI_PUBLIC_YML_PATH), 'w') as file:
        yaml.dump(global_openapi_dict, file, encoding='utf-8', allow_unicode=True, sort_keys=False)


# checks if this object has x-yba-api-visibility set to given visibility
def has_visibility(obj, visibility):
    return X_YBA_API_VISIBILITY in obj and obj[X_YBA_API_VISIBILITY] == visibility


# checks if this object has the x-yba-api-visibility defined
def has_visibility_defined(obj):
    return X_YBA_API_VISIBILITY in obj


# adds a deprecated or preview message to given obj's description
def add_visibility_desc(obj, visibility):
    # TODO: Validate that x-yba-api-since is set to a valid yba version string
    msg = ""
    if visibility == X_YBA_API_VISIBILITY_DEPRECATED:
        msg = DEPRECATED_MSG_FMT.format(obj[X_YBA_API_SINCE])
    elif visibility == X_YBA_API_VISIBILITY_PREVIEW:
        msg = PREVIEW_MSG_FMT.format(obj[X_YBA_API_SINCE])
    if msg not in obj["description"]:
        obj["description"] = msg + obj["description"]
    if visibility == X_YBA_API_VISIBILITY_DEPRECATED:
        # add deprecated: true
        obj["deprecated"] = True


def is_deprecated(obj):
    return has_visibility(obj, X_YBA_API_VISIBILITY_DEPRECATED)


def is_preview(obj):
    return has_visibility(obj, X_YBA_API_VISIBILITY_PREVIEW)


def is_internal(obj):
    return has_visibility(obj, X_YBA_API_VISIBILITY_INTERNAL)


logging.basicConfig(format='%(asctime)s [%(filename)s:%(lineno)d] %(message)s',
                    datefmt='%Y-%m-%d:%H:%M:%S',
                    level=logging.DEBUG)
logger = logging.getLogger(__name__)
load_global_file()
# Validate before removing internal components, so that internal parts of the API are checked too
logger.info("Validating " + X_YBA_API_PREFIX + "* vendor extension names")
validate_vendor_ext_names()
logger.info("Validating " + X_YBA_API_STREAM_RESPONSE + " in paths")
process_stream_response_in_paths()
logger.info("Validating " + X_YBA_API_ACCEPTED + " in paths")
process_accepted_in_paths()
logger.info("Expanding " + X_YBA_API_IDEMPOTENT + " in paths")
expand_idempotent_operations()
remove_internal_components()
logger.info("Processing paths that are marked 'x-yba-api-visibility: deprecated' or 'preview'")
process_visibility_in_paths()
logger.info(("Processing schemas and properties that are marked 'x-yba-api-visibility: deprecated'"
             " or 'preview'"))
process_visibility_in_schemas_and_properties()
logger.info("Processing audit and authz in paths")
process_audit_authz_in_paths()

# write the openapi_public.yaml file
generate_openapi_public_file()
logger.info("Generated public openapi successfully at: " + OPENAPI_PUBLIC_YML_PATH)
