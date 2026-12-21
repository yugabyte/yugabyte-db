#!/bin/python3

from types import SimpleNamespace
from unittest import TestCase
from unittest.mock import MagicMock, call, patch

from ybops.cloud.aws.method import AwsReplaceRootVolumeMethod
from ybops.cloud.azure.method import AzureReplaceRootVolumeMethod
from ybops.cloud.gcp.method import GcpReplaceRootVolumeMethod
from ybops.common.exceptions import YBOpsRuntimeError


class TestReplaceRootVolume(TestCase):
    def _aws_method(self, cloud):
        method = object.__new__(AwsReplaceRootVolumeMethod)
        method.cloud = cloud
        return method

    def _aws_cloud(self, failing_volume):
        cloud = MagicMock()
        cloud.name = "aws"
        cloud.get_disk.return_value = None

        def mount_disk(host_info, volume, label):
            if volume == failing_volume:
                raise RuntimeError("attach failed")
        cloud.mount_disk.side_effect = mount_disk
        return cloud

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_attach_reattaches_the_original_root(self, _):
        cloud = self._aws_cloud(failing_volume="vol-new")
        host_info = {"id": "i-1"}
        args = SimpleNamespace(search_pattern="yb-n1", replacement_disk="vol-new",
                               root_device_name="/dev/sda1", boot_script=None)

        with self.assertRaisesRegex(RuntimeError, "attach failed"):
            self._aws_method(cloud)._replace_root_volume(args, host_info, "vol-old")

        cloud.unmount_disk.assert_called_once_with(host_info, "vol-old")
        self.assertEqual(cloud.mount_disk.call_args_list, [
            call(host_info, "vol-new", "/dev/sda1"),
            call(host_info, "vol-old", "/dev/sda1"),
        ])
        cloud.start_instance.assert_called_once()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_successful_swap_attaches_only_the_new_root(self, _):
        cloud = self._aws_cloud(failing_volume=None)
        host_info = {"id": "i-1"}
        args = SimpleNamespace(search_pattern="yb-n1", replacement_disk="vol-new",
                               root_device_name="/dev/sda1", boot_script=None)

        self._aws_method(cloud)._replace_root_volume(args, host_info, "vol-old")

        cloud.mount_disk.assert_called_once_with(host_info, "vol-new", "/dev/sda1")
        cloud.start_instance.assert_called_once()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_attach_that_left_the_replacement_attached_detaches_it(self, _):
        # The attach call went through, but the step after it failed, as when the volume_in_use
        # waiter gives up or setting DeleteOnTermination fails.
        cloud = MagicMock()
        cloud.name = "aws"
        attached = {"vol-old": False, "vol-new": False}

        def get_disk(host_info, volume, args):
            if attached[volume]:
                return {"State": "in-use",
                        "Attachments": [{"InstanceId": "i-1", "State": "attached"}]}
            return {"State": "available", "Attachments": []}

        def mount_disk(host_info, volume, label):
            if any(attached.values()):
                raise RuntimeError("device {} already in use".format(label))
            attached[volume] = True
            if volume == "vol-new":
                raise RuntimeError("waiter failed")

        def unmount_disk(host_info, volume):
            attached[volume] = False

        attached["vol-old"] = True
        cloud.get_disk.side_effect = get_disk
        cloud.mount_disk.side_effect = mount_disk
        cloud.unmount_disk.side_effect = unmount_disk
        host_info = {"id": "i-1"}
        args = SimpleNamespace(search_pattern="yb-n1", replacement_disk="vol-new",
                               root_device_name="/dev/sda1", boot_script=None)

        with self.assertRaisesRegex(RuntimeError, "waiter failed"):
            self._aws_method(cloud)._replace_root_volume(args, host_info, "vol-old")

        self.assertEqual(cloud.unmount_disk.call_args_list, [
            call(host_info, "vol-old"),
            call(host_info, "vol-new"),
        ])
        self.assertEqual(attached, {"vol-old": True, "vol-new": False})
        cloud.start_instance.assert_called_once()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_reattach_reports_both_errors_and_leaves_the_instance_stopped(self, _):
        cloud = MagicMock()
        cloud.name = "aws"
        cloud.get_disk.return_value = None
        cloud.mount_disk.side_effect = RuntimeError("attach failed")
        host_info = {"id": "i-1"}
        args = SimpleNamespace(search_pattern="yb-n1", replacement_disk="vol-new",
                               root_device_name="/dev/sda1", boot_script=None)

        with self.assertRaises(YBOpsRuntimeError) as raised:
            self._aws_method(cloud)._replace_root_volume(args, host_info, "vol-old")

        self.assertIn("vol-new", str(raised.exception))
        self.assertIn("vol-old", str(raised.exception))
        self.assertEqual(cloud.mount_disk.call_count, 2)
        cloud.start_instance.assert_not_called()

    def _aws_cloud_with_volume_states(self, state, unmount_disk):
        """state maps each volume to attached, detaching or available on instance i-1."""
        cloud = MagicMock()
        cloud.name = "aws"

        def get_disk(host_info, volume, args):
            if state[volume] == "available":
                return {"State": "available", "Attachments": []}
            return {"State": "in-use",
                    "Attachments": [{"InstanceId": "i-1", "State": state[volume]}]}

        def mount_disk(host_info, volume, label):
            state[volume] = "attached"
        cloud.get_disk.side_effect = get_disk
        cloud.mount_disk.side_effect = mount_disk
        cloud.unmount_disk.side_effect = unmount_disk
        return cloud

    def _swap_args(self):
        return SimpleNamespace(search_pattern="yb-n1", replacement_disk="vol-new",
                               root_device_name="/dev/sda1", boot_script=None)

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_detach_that_detached_the_root_reattaches_it(self, _):
        # The detach went through, then waiting for it failed.
        state = {"vol-old": "attached", "vol-new": "available"}

        def unmount_disk(host_info, volume):
            state[volume] = "available"
            raise RuntimeError("detach waiter failed")
        cloud = self._aws_cloud_with_volume_states(state, unmount_disk)
        host_info = {"id": "i-1"}

        with self.assertRaisesRegex(RuntimeError, "detach waiter failed"):
            self._aws_method(cloud)._replace_root_volume(self._swap_args(), host_info, "vol-old")

        cloud.mount_disk.assert_called_once_with(host_info, "vol-old", "/dev/sda1")
        self.assertEqual(state, {"vol-old": "attached", "vol-new": "available"})
        cloud.start_instance.assert_called_once()

    @patch("ybops.cloud.common.method.time.sleep")
    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_detach_still_in_flight_waits_then_reattaches_the_root(self, _, sleep):
        state = {"vol-old": "attached", "vol-new": "available"}

        def unmount_disk(host_info, volume):
            state[volume] = "detaching"
            raise RuntimeError("detach failed")

        def finish_detach(seconds):
            state["vol-old"] = "available"
        sleep.side_effect = finish_detach
        cloud = self._aws_cloud_with_volume_states(state, unmount_disk)
        host_info = {"id": "i-1"}

        with self.assertRaisesRegex(RuntimeError, "detach failed"):
            self._aws_method(cloud)._replace_root_volume(self._swap_args(), host_info, "vol-old")

        sleep.assert_called_once()
        cloud.mount_disk.assert_called_once_with(host_info, "vol-old", "/dev/sda1")
        cloud.start_instance.assert_called_once()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_rejected_detach_starts_the_instance_on_its_root(self, _):
        state = {"vol-old": "attached", "vol-new": "available"}
        cloud = self._aws_cloud_with_volume_states(
            state, RuntimeError("detach rejected"))
        host_info = {"id": "i-1"}

        with self.assertRaisesRegex(RuntimeError, "detach rejected"):
            self._aws_method(cloud)._replace_root_volume(self._swap_args(), host_info, "vol-old")

        cloud.mount_disk.assert_not_called()
        cloud.start_instance.assert_called_once()

    @patch.object(AzureReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_azure_swap_attaches_the_new_disk_without_detaching(self, _):
        cloud = MagicMock()
        cloud.name = "azu"
        method = object.__new__(AzureReplaceRootVolumeMethod)
        method.cloud = cloud
        host_info = {"id": "i-1"}
        args = SimpleNamespace(search_pattern="yb-n1", replacement_disk="disk-new",
                               boot_script=None)

        method._replace_root_volume(args, host_info, "disk-old")

        cloud.unmount_disk.assert_not_called()
        cloud.mount_disk.assert_called_once_with(host_info, "disk-new")
        cloud.start_instance.assert_called_once()

    def _gcp_swap(self, fail_after_attach):
        """Swaps yb-n1's boot disk to yb-n1-new on a fake instance with one boot slot."""
        url = "https://www.googleapis.com/compute/v1/projects/p/zones/z/disks/{}"
        cloud = MagicMock()
        cloud.name = "gcp"
        cloud.get_disk.return_value = None
        boot = {"disk": url.format("yb-n1")}

        def get_instances(zone, name, node_uuid=None):
            return {"root_volume": boot["disk"], "root_volume_device_name": "persistent-disk-0"}

        def unmount_disk(host_info, device_name):
            boot["disk"] = None

        def mount_disk(host_info, body):
            if boot["disk"] is not None:
                raise RuntimeError("Instance already has a boot disk")
            name = body["source"].split("/")[-1]
            if name == "yb-n1-new" and not fail_after_attach:
                raise RuntimeError("attach failed")
            boot["disk"] = url.format(name)
            if name == "yb-n1-new":
                raise RuntimeError("injected failure after the attach")
        cloud.get_admin.return_value.get_instances.side_effect = get_instances
        cloud.unmount_disk.side_effect = unmount_disk
        cloud.mount_disk.side_effect = mount_disk
        method = object.__new__(GcpReplaceRootVolumeMethod)
        method.cloud = cloud
        args = SimpleNamespace(search_pattern="yb-n1", zone="z", node_uuid=None,
                               replacement_disk="projects/p/zones/z/disks/yb-n1-new",
                               boot_script=None)
        with patch.object(GcpReplaceRootVolumeMethod, "get_server_ports_to_check",
                          return_value=[22]):
            with self.assertRaises(RuntimeError) as raised:
                method._replace_root_volume(args, vars(args), "persistent-disk-0")
        return cloud, boot["disk"], raised.exception

    def test_gcp_failed_attach_that_left_the_replacement_on_the_boot_slot_detaches_it(self):
        cloud, boot, error = self._gcp_swap(fail_after_attach=True)

        self.assertIn("injected failure", str(error))
        self.assertEqual(cloud.unmount_disk.call_count, 2)
        self.assertTrue(boot.endswith("/projects/p/zones/z/disks/yb-n1"))
        cloud.start_instance.assert_called_once()

    def test_gcp_failed_attach_reattaches_the_original_root(self):
        cloud, boot, error = self._gcp_swap(fail_after_attach=False)

        self.assertIn("attach failed", str(error))
        cloud.unmount_disk.assert_called_once()
        self.assertTrue(boot.endswith("/projects/p/zones/z/disks/yb-n1"))
        cloud.start_instance.assert_called_once()

    def test_gcp_original_root_is_the_disk_named_after_the_instance(self):
        method = object.__new__(GcpReplaceRootVolumeMethod)
        args = SimpleNamespace(
            search_pattern="yb-n1",
            replacement_disk="projects/p/zones/z/disks/yb-n1-new")

        self.assertEqual(method._original_root_volume(args, "persistent-disk-0"),
                         "projects/p/zones/z/disks/yb-n1")
