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
from unittest.mock import MagicMock

from ybops.cloud.gcp.method import GcpUpdateMetadataSshKeysMethod
from ybops.cloud.gcp.utils import GoogleCloudAdmin
from ybops.common.exceptions import YBOpsRuntimeError

K1 = "ssh-rsa AAAAold"
K2 = "ssh-rsa AAAAnew"


class MetadataTestBase(TestCase):

    def setUp(self):
        self.admin = GoogleCloudAdmin.__new__(GoogleCloudAdmin)
        self.admin.project = "proj"
        self.admin.compute = MagicMock()
        self.admin.waiter = MagicMock()
        self.admin.import_os_login_ssh_key = MagicMock()
        self.instances = self.admin.compute.instances.return_value

    def _set_items(self, items):
        self.instances.get.return_value.execute.return_value = {
            "metadata": {"fingerprint": "fp", "items": items}}

    def _ssh_keys(self, value):
        self._set_items([{"key": "server_type", "value": "cluster-server"},
                         {"key": "ssh-keys", "value": value}])

    def _written_items(self):
        body = self.instances.setMetadata.call_args.kwargs["body"]
        self.assertEqual("fp", body["fingerprint"])
        self.admin.waiter.wait.assert_called_once()
        return {item["key"]: item["value"] for item in body["items"]}


class TestAddMetadataSshKey(MetadataTestBase):

    def test_adds_key_for_users_of_old_key_and_keeps_other_entries(self):
        self._ssh_keys("centos:{} centos\nbob:ssh-rsa B bob".format(K1))

        self.admin.add_metadata_ssh_key("us-west1-a", "yb-n1", K2, "ec2-user", K1)

        items = self._written_items()
        self.assertEqual("cluster-server", items["server_type"])
        self.assertEqual(["centos:{} centos".format(K1), "bob:ssh-rsa B bob",
                          "centos:{} centos".format(K2)], items["ssh-keys"].splitlines())

    def test_adds_key_for_ssh_user_when_old_key_is_absent(self):
        self._ssh_keys("centos:ssh-rsa K0 centos")

        self.admin.add_metadata_ssh_key("us-west1-a", "yb-n1", K2, "ec2-user", K1)

        self.assertEqual(["centos:ssh-rsa K0 centos", "ec2-user:{} ec2-user".format(K2)],
                         self._written_items()["ssh-keys"].splitlines())

    def test_entry_drops_the_key_comment(self):
        self._ssh_keys("centos:{} centos".format(K1))

        self.admin.add_metadata_ssh_key("us-west1-a", "yb-n1", K2 + " yb-key-comment",
                                        "ec2-user", K1)

        self.assertEqual("centos:{} centos".format(K2),
                         self._written_items()["ssh-keys"].splitlines()[-1])

    def test_adds_ssh_keys_item_when_missing(self):
        self._set_items([{"key": "server_type", "value": "cluster-server"}])

        self.admin.add_metadata_ssh_key("us-west1-a", "yb-n1", K2, "ec2-user")

        self.assertEqual("ec2-user:{} ec2-user".format(K2), self._written_items()["ssh-keys"])

    def test_no_update_when_key_already_present(self):
        # A retried rotation must not add the key twice.
        self._ssh_keys("centos:{} centos\ncentos:{} other-comment".format(K1, K2))

        self.admin.add_metadata_ssh_key("us-west1-a", "yb-n1", K2, "ec2-user", K1)

        self.instances.setMetadata.assert_not_called()

    def test_os_login_imports_key_instead_of_metadata(self):
        self._set_items([{"key": "enable-oslogin", "value": "TRUE"}])

        self.admin.add_metadata_ssh_key("us-west1-a", "yb-n1", K2, "ec2-user", K1)

        self.admin.import_os_login_ssh_key.assert_called_once_with(K2)
        self.instances.setMetadata.assert_not_called()


class TestRemoveMetadataSshKey(MetadataTestBase):

    def test_removes_old_key_for_every_user_and_keeps_others(self):
        self._ssh_keys("centos:{} centos\nbob:{} bob\ncentos:{} centos\nbad-line".format(
            K1, K1, K2))

        self.admin.remove_metadata_ssh_key("us-west1-a", "yb-n1", K1)

        self.assertEqual(["centos:{} centos".format(K2), "bad-line"],
                         self._written_items()["ssh-keys"].splitlines())

    def test_no_update_when_old_key_is_absent(self):
        self._ssh_keys("centos:{} centos".format(K2))

        self.admin.remove_metadata_ssh_key("us-west1-a", "yb-n1", K1)

        self.instances.setMetadata.assert_not_called()

    def test_no_update_without_ssh_keys(self):
        self._set_items([{"key": "server_type", "value": "cluster-server"}])

        self.admin.remove_metadata_ssh_key("us-west1-a", "yb-n1", K1)

        self.instances.setMetadata.assert_not_called()

    def test_os_login_leaves_profile_alone(self):
        self._set_items([{"key": "enable-oslogin", "value": "true"},
                         {"key": "ssh-keys", "value": "centos:{} centos".format(K1)}])

        self.admin.remove_metadata_ssh_key("us-west1-a", "yb-n1", K1)

        self.instances.setMetadata.assert_not_called()


class TestUpdateMetadataSshKeysMethod(TestCase):

    def setUp(self):
        base_command = MagicMock()
        self.admin = base_command.cloud.get_admin.return_value
        self.method = GcpUpdateMetadataSshKeysMethod(base_command)

    def _args(self, **kwargs):
        args = dict(zone="us-west1-a", search_pattern="yb-n1", ssh_user="ec2-user",
                    add_public_key=None, old_public_key=None, remove_public_key=None)
        args.update(kwargs)
        return SimpleNamespace(**args)

    def test_add(self):
        self.method.callback(self._args(add_public_key=K2, old_public_key=K1))

        self.admin.add_metadata_ssh_key.assert_called_once_with(
            "us-west1-a", "yb-n1", K2, "ec2-user", K1)
        self.admin.remove_metadata_ssh_key.assert_not_called()

    def test_remove(self):
        self.method.callback(self._args(remove_public_key=K1))

        self.admin.remove_metadata_ssh_key.assert_called_once_with("us-west1-a", "yb-n1", K1)
        self.admin.add_metadata_ssh_key.assert_not_called()

    def test_needs_exactly_one_action(self):
        with self.assertRaises(YBOpsRuntimeError):
            self.method.callback(self._args())
        with self.assertRaises(YBOpsRuntimeError):
            self.method.callback(self._args(add_public_key=K2, remove_public_key=K1))

    def test_add_needs_ssh_user(self):
        with self.assertRaisesRegex(YBOpsRuntimeError, "ssh_user"):
            self.method.callback(self._args(add_public_key=K2, ssh_user=None))
