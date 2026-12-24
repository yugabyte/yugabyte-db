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
from unittest.mock import MagicMock
import io
import json

from googleapiclient.errors import HttpError

from ybops.cloud.gcp.method import GcpCreateInstancesMethod, GcpQueryOsLoginUserMethod, \
    GcpUpdateMetadataSshKeysMethod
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


def forbidden():
    return HttpError(SimpleNamespace(status=403, reason="Forbidden"), b"")


class TestProjectOsLogin(MetadataTestBase):

    def setUp(self):
        super().setUp()
        self.project_get = self.admin.compute.projects.return_value.get

    def _set_project_items(self, items):
        self.project_get.return_value.execute.return_value = {
            "commonInstanceMetadata": {"items": items}}

    def test_project_enables_os_login(self):
        self._set_project_items([{"key": "enable-oslogin", "value": "TRUE"}])

        self.assertTrue(self.admin.is_os_login_enabled_by_project())
        self.project_get.assert_called_once_with(project="proj")

    def test_project_without_os_login(self):
        for items in ([], [{"key": "enable-oslogin", "value": "FALSE"}],
                      [{"key": "ssh-keys", "value": "bob:ssh-rsa B bob"}]):
            self._set_project_items(items)
            self.assertFalse(self.admin.is_os_login_enabled_by_project())

    def test_project_without_metadata(self):
        self.project_get.return_value.execute.return_value = {"name": "proj"}

        self.assertFalse(self.admin.is_os_login_enabled_by_project())

    def test_project_that_cannot_be_read_counts_as_off(self):
        # compute.projects.get is not a permission providers had to have before this lookup.
        self.project_get.return_value.execute.side_effect = forbidden()

        self.assertFalse(self.admin.is_os_login_enabled_by_project())

    def test_project_read_error_counts_as_off(self):
        self.project_get.return_value.execute.side_effect = HttpError(
            SimpleNamespace(status=500, reason="Internal Server Error"), b"")

        with self.assertLogs(level="WARNING") as logs:
            self.assertFalse(self.admin.is_os_login_enabled_by_project())
        self.assertIn("Failed to read the metadata of project proj", logs.output[0])

    def test_rotation_imports_key_when_only_the_project_enables_os_login(self):
        self._ssh_keys("sa_1:{} sa_1".format(K1))
        self._set_project_items([{"key": "enable-oslogin", "value": "TRUE"}])

        self.admin.add_metadata_ssh_key("us-west1-a", "yb-n1", K2, "sa_1", K1)

        self.admin.import_os_login_ssh_key.assert_called_once_with(K2)
        self.instances.setMetadata.assert_not_called()

    def test_rotation_leaves_profile_alone_when_only_the_project_enables_os_login(self):
        self._ssh_keys("sa_1:{} sa_1".format(K1))
        self._set_project_items([{"key": "enable-oslogin", "value": "TRUE"}])

        self.admin.remove_metadata_ssh_key("us-west1-a", "yb-n1", K1)

        self.instances.setMetadata.assert_not_called()

    def test_instance_value_overrides_the_project(self):
        self._set_items([{"key": "enable-oslogin", "value": "FALSE"},
                         {"key": "ssh-keys", "value": "centos:{} centos".format(K1)}])
        self._set_project_items([{"key": "enable-oslogin", "value": "TRUE"}])

        self.admin.add_metadata_ssh_key("us-west1-a", "yb-n1", K2, "ec2-user", K1)

        self.admin.import_os_login_ssh_key.assert_not_called()
        self.project_get.assert_not_called()
        self.assertEqual(["centos:{} centos".format(K1), "centos:{} centos".format(K2)],
                         self._written_items()["ssh-keys"].splitlines())

    def test_rotation_uses_metadata_when_project_cannot_be_read(self):
        self._ssh_keys("centos:{} centos".format(K1))
        self.project_get.return_value.execute.side_effect = forbidden()

        self.admin.add_metadata_ssh_key("us-west1-a", "yb-n1", K2, "ec2-user", K1)

        self.admin.import_os_login_ssh_key.assert_not_called()
        self.assertEqual(["centos:{} centos".format(K1), "centos:{} centos".format(K2)],
                         self._written_items()["ssh-keys"].splitlines())


class TestOsLoginPosixUsername(TestCase):

    def setUp(self):
        self.admin = GoogleCloudAdmin.__new__(GoogleCloudAdmin)
        self.admin.project = "proj"
        self.admin.credentials = SimpleNamespace(
            service_account_email="yba@proj.iam.gserviceaccount.com")
        self.admin.oslogin = MagicMock()
        self.get_profile = self.admin.oslogin.users.return_value.getLoginProfile

    def test_returns_primary_posix_account(self):
        self.get_profile.return_value.execute.return_value = {"posixAccounts": [
            {"username": "sa_other"}, {"username": "sa_1234567890", "primary": True}]}

        self.assertEqual("sa_1234567890", self.admin.get_os_login_posix_username())
        self.get_profile.assert_called_once_with(
            name="users/yba@proj.iam.gserviceaccount.com", projectId="proj")

    def test_profile_without_posix_account(self):
        self.get_profile.return_value.execute.return_value = {"name": "1234567890"}

        with self.assertRaisesRegex(YBOpsRuntimeError, "no POSIX account"):
            self.admin.get_os_login_posix_username()

    def test_profile_that_cannot_be_read(self):
        self.get_profile.return_value.execute.side_effect = forbidden()

        with self.assertRaisesRegex(YBOpsRuntimeError, "Failed to read the OS Login profile"):
            self.admin.get_os_login_posix_username()

    def test_credentials_without_a_principal(self):
        self.admin.credentials = SimpleNamespace(
            service_account_email="default", refresh=MagicMock())

        with self.assertRaisesRegex(YBOpsRuntimeError, "principal"):
            self.admin.get_os_login_posix_username()
        self.get_profile.assert_not_called()

    def test_query_method_prints_the_username(self):
        base_command = MagicMock()
        base_command.cloud.get_admin.return_value.get_os_login_posix_username.return_value = \
            "sa_1234567890"
        stdout = io.StringIO()

        with redirect_stdout(stdout):
            GcpQueryOsLoginUserMethod(base_command).callback(SimpleNamespace())

        self.assertEqual({"username": "sa_1234567890"}, json.loads(stdout.getvalue()))


class TestPrepareOsLogin(TestCase):
    """Covers when a create imports the SSH key into the OS Login profile."""

    def setUp(self):
        base_command = MagicMock()
        self.admin = base_command.cloud.get_admin.return_value
        self.admin.project = "proj"
        self.admin.get_template_os_login_metadata.return_value = None
        self.admin.is_os_login_enabled_by_template.return_value = False
        self.admin.is_os_login_enabled_by_project.return_value = False
        self.admin.import_os_login_ssh_key.return_value = "sa_1"
        self.method = GcpCreateInstancesMethod(base_command)
        self.method.SSH_USER = "sa_1"

    def _args(self, read_template):
        return SimpleNamespace(instance_template="tmpl", read_instance_template=read_template)

    def test_no_import_without_os_login(self):
        self.method._prepare_os_login(self._args(False), K1)

        self.admin.get_template_os_login_metadata.assert_called_once_with(None)
        self.admin.import_os_login_ssh_key.assert_not_called()

    def test_project_os_login_imports_key_without_reading_the_template(self):
        self.admin.is_os_login_enabled_by_project.return_value = True

        self.method._prepare_os_login(self._args(False), K1)

        self.admin.get_template_os_login_metadata.assert_called_once_with(None)
        self.admin.import_os_login_ssh_key.assert_called_once_with(K1)

    def test_project_os_login_rejects_another_ssh_user(self):
        self.admin.is_os_login_enabled_by_project.return_value = True
        self.method.SSH_USER = "centos"

        with self.assertRaisesRegex(
                YBOpsRuntimeError, "Project proj enables OS Login.*POSIX user sa_1.*is centos"):
            self.method._prepare_os_login(self._args(False), K1)

    def test_template_os_login_imports_key(self):
        self.admin.get_template_os_login_metadata.return_value = {
            "key": "enable-oslogin", "value": "TRUE"}
        self.admin.is_os_login_enabled_by_template.return_value = True
        self.method.SSH_USER = "centos"

        with self.assertRaisesRegex(YBOpsRuntimeError, "Instance template tmpl enables OS Login"):
            self.method._prepare_os_login(self._args(True), K1)

        self.admin.import_os_login_ssh_key.assert_called_once_with(K1)
        self.admin.is_os_login_enabled_by_project.assert_not_called()

    def test_template_that_turns_os_login_off_overrides_the_project(self):
        self.admin.get_template_os_login_metadata.return_value = {
            "key": "enable-oslogin", "value": "FALSE"}
        self.admin.is_os_login_enabled_by_project.return_value = True

        self.method._prepare_os_login(self._args(True), K1)

        self.admin.import_os_login_ssh_key.assert_not_called()
        self.admin.is_os_login_enabled_by_project.assert_not_called()

    def test_template_without_os_login_setting_falls_back_to_the_project(self):
        self.admin.is_os_login_enabled_by_project.return_value = True

        self.method._prepare_os_login(self._args(True), K1)

        self.admin.get_template_os_login_metadata.assert_called_once_with("tmpl")
        self.admin.import_os_login_ssh_key.assert_called_once_with(K1)


class TestCreateInstanceOsLoginMetadata(TestCase):
    """Only a template's enable-oslogin is copied to the instance; the project's applies as is."""

    def _create(self, template_item):
        admin = GoogleCloudAdmin.__new__(GoogleCloudAdmin)
        admin.project = "proj"
        admin.compute = MagicMock()
        admin.waiter = MagicMock()
        admin.get_shared_vpc_project = MagicMock(return_value="proj")
        admin.get_template_disk_kms_keys = MagicMock(return_value=(None, None))
        admin._get_boot_disk_type = MagicMock(return_value="zones/us-west1-a/diskTypes/pd-ssd")
        admin.get_template_os_login_metadata = MagicMock(return_value=template_item)
        admin.is_os_login_enabled_by_project = MagicMock(return_value=True)
        admin.create_instance(
            "us-west1", "us-west1-a", "subnet", "yb-n1", "n1-standard-4", "cluster-server",
            False, False, "image", 0, "persistent", 100, ssh_keys="sa_1:{} sa_1".format(K1),
            assign_public_ip=False)
        body = admin.compute.instances.return_value.insert.call_args.kwargs["body"]
        return [item["key"] for item in body["metadata"]["items"]]

    def test_project_os_login_is_not_copied_to_the_instance(self):
        self.assertNotIn("enable-oslogin", self._create(None))

    def test_template_os_login_is_copied_to_the_instance(self):
        self.assertIn("enable-oslogin", self._create({"key": "enable-oslogin", "value": "TRUE"}))
