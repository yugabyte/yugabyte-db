#!/bin/python3
#
# Copyright 2026 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt


from unittest import TestCase
from unittest.mock import MagicMock, patch

from ybops.cloud.gcp.cloud import GcpCloud
from ybops.cloud.gcp.utils import GoogleCloudAdmin, Waiter
from ybops.common.exceptions import YBOpsRuntimeError

HOST = {"zone": "us-west1-a", "search_pattern": "yb-n1"}


@patch("ybops.cloud.gcp.utils.time.sleep")
class TestStopAndStartWhileInProgress(TestCase):
    """A retried task can find the instance still stopping or starting from the earlier try."""

    def setUp(self):
        self.compute = MagicMock()
        self.instances = self.compute.instances.return_value
        self.operations = self.compute.zoneOperations.return_value
        admin = GoogleCloudAdmin.__new__(GoogleCloudAdmin)
        admin.project = "proj"
        admin.compute = self.compute
        admin.waiter = Waiter("proj", self.compute)
        admin.get_instances = MagicMock()
        self.cloud = GcpCloud.__new__(GcpCloud)
        self.cloud.admin = admin
        self.cloud.wait_for_server_ports = MagicMock()

    def _set_instance(self, state, running_operation, polls=()):
        self.cloud.admin.get_instances.return_value = {
            "name": "yb-n1", "zone": "us-west1-a", "private_ip": "192.0.2.1",
            "instance_state": state}
        self.operations.list.return_value.execute.return_value = (
            {"items": [running_operation]} if running_operation else {})
        self.operations.get.return_value.execute.side_effect = polls

    def _assert_waited_for(self, name, operation_type, polls):
        self.assertIn('operationType = "{}"'.format(operation_type),
                      self.operations.list.call_args.kwargs["filter"])
        self.assertEqual(polls, self.operations.get.call_count)
        self.operations.get.assert_called_with(
            project="proj", zone="us-west1-a", operation=name)
        self.instances.stop.assert_not_called()
        self.instances.start.assert_not_called()

    def test_stop_waits_for_the_stop_in_progress(self, _):
        self._set_instance("STOPPING", {"id": "42", "name": "operation-stop"},
                           [{"status": "RUNNING"}, {"status": "DONE"}])

        self.cloud.stop_instance(HOST)

        self._assert_waited_for("operation-stop", "stop", polls=2)

    def test_start_waits_for_the_start_in_progress(self, _):
        for state in ("PROVISIONING", "STAGING"):
            with self.subTest(state=state):
                self.operations.get.reset_mock()
                self.cloud.wait_for_server_ports.reset_mock()
                self._set_instance(state, {"id": "43", "name": "operation-start"},
                                   [{"status": "RUNNING"}, {"status": "DONE"}])

                self.cloud.start_instance(HOST, [22])

                self._assert_waited_for("operation-start", "start", polls=2)
                self.cloud.wait_for_server_ports.assert_called_once_with(
                    "192.0.2.1", "yb-n1", [22])

    def test_stop_in_progress_that_fails_is_raised(self, _):
        self._set_instance("STOPPING", {"id": "42", "name": "operation-stop"},
                           [{"status": "DONE", "error": "stop failed"}])

        with self.assertRaisesRegex(YBOpsRuntimeError, "stop failed"):
            self.cloud.stop_instance(HOST)

    def test_stop_that_finished_before_the_lookup_is_not_waited_for(self, _):
        self._set_instance("STOPPING", None)

        self.cloud.stop_instance(HOST)

        self.operations.get.assert_not_called()
