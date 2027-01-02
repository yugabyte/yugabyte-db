#!/bin/python3
#
# Copyright 2026 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

from contextlib import redirect_stdout
from types import SimpleNamespace
from unittest import TestCase
from unittest.mock import MagicMock, patch
import base64
import io
import json
import logging

import requests

from ybops.cloud.azure.cloud import AzureCloud
from ybops.cloud.azure.method import AzureQueryHostIdentityMethod
from ybops.common.exceptions import YBOpsRuntimeError


def jwt(claims):
    def segment(value):
        return base64.urlsafe_b64encode(json.dumps(value).encode()).decode().rstrip("=")
    return "{}.{}.signature".format(segment({"alg": "RS256"}), segment(claims))


def response(status_code, body):
    result = MagicMock()
    result.status_code = status_code
    if isinstance(body, Exception):
        result.json.side_effect = body
    else:
        result.json.return_value = body
    return result


class TestAzureHostIdentity(TestCase):

    def setUp(self):
        self.cloud = AzureCloud.__new__(AzureCloud)
        patcher = patch("ybops.cloud.azure.cloud.requests.Session")
        self.session = patcher.start().return_value.__enter__.return_value
        self.addCleanup(patcher.stop)

    def _token_response(self, claims, **fields):
        self.session.get.return_value = response(200, dict(access_token=jwt(claims), **fields))

    def test_reads_client_and_tenant(self):
        self._token_response({"tid": "tenant-1", "appid": "app-1"}, client_id="client-1")

        self.assertEqual({"client_id": "client-1", "tenant_id": "tenant-1"},
                         self.cloud.get_host_identity())

    def test_asks_imds_directly_for_the_default_identity(self):
        self._token_response({"tid": "tenant-1"}, client_id="client-1")

        self.cloud.get_host_identity()

        # A proxy from the environment would not reach this VM's metadata service.
        self.assertFalse(self.session.trust_env)
        url = self.session.get.call_args.args[0]
        self.assertTrue(url.startswith("http://169.254.169.254/metadata/identity/oauth2/token?"))
        self.assertIn("resource=https://management.azure.com/", url)
        self.assertNotIn("client_id", url)
        self.assertEqual({"Metadata": "true"}, self.session.get.call_args.kwargs["headers"])

    def test_client_id_falls_back_to_the_token_claim(self):
        self._token_response({"tid": "tenant-1", "appid": "app-1"})

        self.assertEqual({"client_id": "app-1", "tenant_id": "tenant-1"},
                         self.cloud.get_host_identity())

    def test_token_that_cannot_be_decoded_gives_no_tenant(self):
        self.session.get.return_value = response(
            200, {"access_token": "not-a-jwt", "client_id": "client-1"})

        self.assertEqual({"client_id": "client-1", "tenant_id": None},
                         self.cloud.get_host_identity())

    def test_token_is_not_returned_or_logged(self):
        self._token_response({"tid": "tenant-1"}, client_id="client-1")
        token = self.session.get.return_value.json.return_value["access_token"]

        with self.assertLogs(level=logging.DEBUG) as logs:
            logging.debug("capture everything the lookup logs")
            identity = self.cloud.get_host_identity()

        self.assertNotIn(token, json.dumps(identity))
        self.assertNotIn(token, "\n".join(logs.output))

    def test_no_identity(self):
        self.session.get.return_value = response(
            400, {"error": "invalid_request", "error_description": "Identity not found"})

        with self.assertRaisesRegex(YBOpsRuntimeError, "HTTP 400, Identity not found"):
            self.cloud.get_host_identity()

    def test_error_without_a_json_body(self):
        self.session.get.return_value = response(500, ValueError("not JSON"))

        with self.assertRaisesRegex(YBOpsRuntimeError, "HTTP 500$"):
            self.cloud.get_host_identity()

    def test_metadata_service_unreachable(self):
        self.session.get.side_effect = requests.exceptions.ConnectTimeout()

        with self.assertRaisesRegex(YBOpsRuntimeError, "Unable to reach"):
            self.cloud.get_host_identity()

    def test_instance_metadata_is_read_without_a_proxy(self):
        self.session.get.return_value = response(200, {"compute": {"subscriptionId": "sub-1"}})

        self.assertEqual({"compute": {"subscriptionId": "sub-1"}},
                         self.cloud.get_current_host_info(SimpleNamespace()))
        self.assertFalse(self.session.trust_env)
        self.assertEqual("http://169.254.169.254/metadata/instance?api-version=2021-02-01",
                         self.session.get.call_args.args[0])


class TestAzureQueryHostIdentityMethod(TestCase):

    def setUp(self):
        self.base_command = MagicMock()
        self.method = AzureQueryHostIdentityMethod(self.base_command)

    def _run(self):
        stdout = io.StringIO()
        with redirect_stdout(stdout):
            self.method.callback(SimpleNamespace())
        return json.loads(stdout.getvalue())

    def test_needs_no_provider_credentials(self):
        self.assertFalse(self.method.need_validation)

    def test_prints_the_identity(self):
        identity = {"client_id": "client-1", "tenant_id": "tenant-1"}
        self.base_command.cloud.get_host_identity.return_value = identity

        self.assertEqual(identity, self._run())

    def test_prints_the_failure_as_a_string(self):
        self.base_command.cloud.get_host_identity.side_effect = YBOpsRuntimeError("no identity")

        self.assertEqual("no identity", self._run())
