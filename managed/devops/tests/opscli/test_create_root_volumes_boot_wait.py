#!/bin/python3
#
# Copyright 2026 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

from types import SimpleNamespace
from unittest import TestCase
from unittest.mock import MagicMock, call, patch

from ybops.cloud.aws.method import AwsCreateRootVolumesMethod
from ybops.common.exceptions import YBOpsRecoverableError, YBOpsRuntimeError

METHOD_MODULE = "ybops.cloud.common.method"


class TestAwsCreateMasterVolume(TestCase):
    """The temporary instance must not be deleted before its first boot is checked."""

    HOST_INFO = {"id": "i-123", "root_volume": "vol-123", "private_ip": "10.0.0.5"}

    def setUp(self):
        base_command = MagicMock()
        self.cloud = base_command.cloud
        self.method = AwsCreateRootVolumesMethod(base_command)
        self.method.create_method = MagicMock()
        self.method.wait_for_master_instance_boot = MagicMock()
        self.args = SimpleNamespace(search_pattern="abcdef-yb-test-n1", region="us-east-1",
                                    assign_static_public_ip=False)

    def test_deletes_instance_after_boot_wait(self):
        self.cloud.get_host_info.return_value = dict(self.HOST_INFO)
        order = MagicMock()
        order.attach_mock(self.method.wait_for_master_instance_boot, "wait")
        order.attach_mock(self.cloud.delete_instance, "delete")

        self.assertEqual("vol-123", self.method.create_master_volume(self.args))

        self.assertEqual([call.wait(self.args, self.HOST_INFO),
                          call.delete("us-east-1", "i-123", False)], order.mock_calls)

    def test_boot_wait_failure_deletes_instance_and_raises(self):
        self.cloud.get_host_info.return_value = dict(self.HOST_INFO)
        self.method.wait_for_master_instance_boot.side_effect = YBOpsRecoverableError("no key")

        with self.assertRaises(YBOpsRecoverableError):
            self.method.create_master_volume(self.args)

        self.cloud.delete_instance.assert_called_once_with("us-east-1", "i-123", False)

    def test_boot_wait_failure_is_not_replaced_by_cleanup_error(self):
        self.cloud.get_host_info.return_value = dict(self.HOST_INFO)
        self.method.wait_for_master_instance_boot.side_effect = YBOpsRecoverableError("no key")
        self.cloud.delete_instance.side_effect = RuntimeError("throttled")

        with self.assertRaisesRegex(YBOpsRecoverableError, "no key"):
            self.method.create_master_volume(self.args)

        self.cloud.delete_instance.assert_called_once_with("us-east-1", "i-123", False)

    def test_missing_instance_raises_a_clear_error(self):
        self.cloud.get_host_info.return_value = None

        with self.assertRaisesRegex(YBOpsRuntimeError, "abcdef-yb-test-n1"):
            self.method.create_master_volume(self.args)

        self.method.wait_for_master_instance_boot.assert_not_called()


@patch(METHOD_MODULE + ".time.sleep")
@patch(METHOD_MODULE + ".remote_exec_command")
@patch(METHOD_MODULE + ".wait_for_server")
class TestWaitForMasterInstanceBoot(TestCase):

    def setUp(self):
        base_command = MagicMock()
        self.cloud = base_command.cloud
        self.cloud.wait_for_server_ports.return_value = 54422
        self.method = AwsCreateRootVolumesMethod(base_command)
        self.args = SimpleNamespace(search_pattern="abcdef-yb-test-n1", ssh_user="ec2-user",
                                    private_key_file="/keys/k2.pem", ssh2_enabled=False,
                                    custom_ssh_port="54422")
        self.host_info = {"private_ip": "10.0.0.5"}

    def test_connects_over_ssh_with_the_access_key(self, wait_for_server, remote_exec, _):
        wait_for_server.return_value = True
        remote_exec.return_value = (0, "", "")

        self.method.wait_for_master_instance_boot(self.args, self.host_info)

        self.cloud.wait_for_server_ports.assert_called_once_with(
            "10.0.0.5", "abcdef-yb-test-n1", [22, 54422])
        connect_options = wait_for_server.call_args[0][0]
        self.assertEqual("ssh", connect_options["connection_type"])
        self.assertEqual("ec2-user", connect_options["ssh_user"])
        self.assertEqual("/keys/k2.pem", connect_options["private_key_file"])
        self.assertEqual(54422, connect_options["ssh_port"])
        commands = [c[0][1] for c in remote_exec.call_args_list]
        self.assertEqual(2, len(commands))
        self.assertIn("boot-finished", commands[0])
        self.assertEqual("sync", commands[1])
        for c in remote_exec.call_args_list:
            self.assertIs(connect_options, c[0][0])

    def test_boot_wait_is_bounded(self, wait_for_server, remote_exec, _):
        wait_for_server.return_value = True
        remote_exec.return_value = (0, "", "")

        self.method.wait_for_master_instance_boot(self.args, self.host_info)

        boot_wait = remote_exec.call_args_list[0][0][1]
        self.assertTrue(boot_wait.startswith(
            "timeout {} ".format(AwsCreateRootVolumesMethod.FIRST_BOOT_TIMEOUT_SECS)))

    def test_key_rejected_fails_before_waiting_for_boot(self, wait_for_server, remote_exec, _):
        wait_for_server.return_value = False

        with self.assertRaisesRegex(YBOpsRecoverableError, "access key"):
            self.method.wait_for_master_instance_boot(self.args, self.host_info)

        remote_exec.assert_not_called()

    def test_boot_never_finishing_fails(self, wait_for_server, remote_exec, _):
        wait_for_server.return_value = True
        # timeout exits with 124 when the boot does not finish in time.
        remote_exec.return_value = (124, "", "")

        with self.assertRaisesRegex(YBOpsRecoverableError, "First boot did not finish"):
            self.method.wait_for_master_instance_boot(self.args, self.host_info)

        # No sync on a boot that did not finish.
        self.assertEqual(1, remote_exec.call_count)

    def test_sync_failure_fails(self, wait_for_server, remote_exec, _):
        wait_for_server.return_value = True
        remote_exec.side_effect = [(0, "", ""), (1, "", "error")]

        with self.assertRaisesRegex(YBOpsRecoverableError, "sync"):
            self.method.wait_for_master_instance_boot(self.args, self.host_info)
