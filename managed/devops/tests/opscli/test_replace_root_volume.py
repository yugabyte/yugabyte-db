#!/bin/python3

import socket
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

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_attach_with_no_root_attaches_the_recorded_root(self, _):
        # An earlier swap left the instance with no root volume.
        cloud = self._aws_cloud(failing_volume="vol-new")
        host_info = {"id": "i-1"}
        args = self._swap_args()
        args.original_root_volume = "vol-old"

        with self.assertRaisesRegex(RuntimeError, "attach failed"):
            self._aws_method(cloud)._replace_root_volume(args, host_info, None)

        cloud.unmount_disk.assert_not_called()
        self.assertEqual(cloud.mount_disk.call_args_list, [
            call(host_info, "vol-new", "/dev/sda1"),
            call(host_info, "vol-old", "/dev/sda1"),
        ])
        cloud.start_instance.assert_called_once()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_attach_with_no_known_root_leaves_the_instance_stopped(self, _):
        cloud = self._aws_cloud(failing_volume="vol-new")
        host_info = {"id": "i-1"}

        with self.assertRaisesRegex(RuntimeError, "attach failed"):
            self._aws_method(cloud)._replace_root_volume(self._swap_args(), host_info, None)

        cloud.mount_disk.assert_called_once_with(host_info, "vol-new", "/dev/sda1")
        cloud.start_instance.assert_not_called()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_swap_with_no_root_starts_the_instance_on_the_new_root(self, _):
        cloud = self._aws_cloud(failing_volume=None)
        host_info = {"id": "i-1"}

        self._aws_method(cloud)._replace_root_volume(self._swap_args(), host_info, None)

        cloud.unmount_disk.assert_not_called()
        cloud.mount_disk.assert_called_once_with(host_info, "vol-new", "/dev/sda1")
        cloud.start_instance.assert_called_once()

    def test_gcp_failed_attach_that_left_the_replacement_on_the_boot_slot_detaches_it(self):
        gcp = FakeGcpInstance("yb-n1", late_attach_error=RuntimeError("waiter failed"))

        self.assertIn("waiter failed", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach new", "detach new",
                                     "attach yb-n1", "start yb-n1"])

    def test_gcp_failed_attach_reattaches_the_disk_that_was_the_root(self):
        # After an image upgrade, the boot disk is no longer named after the instance.
        gcp = FakeGcpInstance("yb-n1-image-2", attach_error=RuntimeError("attach failed"))

        self.assertIn("attach failed", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1-image-2", "attach new",
                                     "attach yb-n1-image-2", "start yb-n1-image-2"])

    def test_gcp_failed_detach_that_detached_the_root_reattaches_it(self):
        gcp = FakeGcpInstance("yb-n1", late_detach_error=RuntimeError("detach waiter failed"))

        self.assertIn("detach waiter failed", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach yb-n1", "start yb-n1"])

    def test_gcp_rejected_detach_starts_the_instance_on_its_root(self):
        gcp = FakeGcpInstance("yb-n1", detach_error=RuntimeError("detach rejected"))

        self.assertIn("detach rejected", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "start yb-n1"])

    def test_gcp_failed_detach_still_running_waits_then_reattaches_the_root(self):
        gcp = FakeGcpInstance("yb-n1", detach_error=RuntimeError("Operation 1 timed out"),
                              running={"detachDisk": 3})

        self.assertIn("Operation 1 timed out", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "detach done", "attach yb-n1",
                                     "start yb-n1"])

    def test_gcp_failed_detach_that_never_finishes_leaves_the_instance_stopped(self):
        gcp = FakeGcpInstance("yb-n1", detach_error=RuntimeError("Operation 1 timed out"),
                              running={"detachDisk": 10000})

        self.assertIn("Operation 1 timed out", str(gcp.swap()))
        self.assertNotIn("start yb-n1", gcp.calls)

    def test_gcp_failed_attach_still_running_is_detached_before_the_root_goes_back(self):
        gcp = FakeGcpInstance("yb-n1", attach_error=RuntimeError("Operation 2 timed out"),
                              running={"attachDisk": 3})

        self.assertIn("Operation 2 timed out", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach new", "attach done", "detach new",
                                     "attach yb-n1", "start yb-n1"])

    def test_gcp_detach_still_running_after_a_timeout_is_not_repeated(self):
        gcp = FakeGcpInstance("yb-n1", detach_error=socket.timeout("timed out"),
                              running={"detachDisk": 2})

        self.assertIsNone(gcp.swap())
        self.assertEqual(gcp.calls, ["detach yb-n1", "detach done", "attach new", "start new"])

    def test_gcp_swap_completes_when_the_checks_fail(self):
        gcp = FakeGcpInstance("yb-n1", check_error=RuntimeError("list failed"))

        self.assertIsNone(gcp.swap())
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach new", "start new"])

    def test_gcp_failed_attach_reattaches_the_root_when_the_checks_fail(self):
        gcp = FakeGcpInstance("yb-n1", attach_error=RuntimeError("attach failed"),
                              check_error=RuntimeError("list failed"))

        self.assertIn("attach failed", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach new", "attach yb-n1",
                                     "start yb-n1"])

    def test_gcp_detach_that_went_through_before_a_timeout_is_not_repeated(self):
        gcp = FakeGcpInstance("yb-n1", late_detach_error=socket.timeout("timed out"))

        self.assertIsNone(gcp.swap())
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach new", "start new"])

    def test_gcp_attach_that_went_through_before_a_timeout_is_not_repeated(self):
        gcp = FakeGcpInstance("yb-n1", late_attach_error=socket.timeout("timed out"))

        self.assertIsNone(gcp.swap())
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach new", "start new"])

    def test_gcp_failed_attach_with_no_root_attaches_the_recorded_root(self):
        gcp = FakeGcpInstance(None, attach_error=RuntimeError("attach failed"))

        self.assertIn("attach failed", str(gcp.swap(recorded_root=GCP_DISK_URL.format("yb-n1"))))
        self.assertEqual(gcp.calls, ["attach new", "attach yb-n1", "start yb-n1"])

    def test_gcp_failed_attach_with_no_known_root_leaves_the_instance_stopped(self):
        gcp = FakeGcpInstance(None, attach_error=RuntimeError("attach failed"))

        self.assertIn("attach failed", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["attach new"])


GCP_DISK_URL = "https://www.googleapis.com/compute/v1/projects/p/zones/z/disks/{}"


class FakeGcpInstance:
    """Instance yb-n1 with one boot slot. The given errors are raised by the first detach and by
    attaching the replacement, disk "new"; the late ones after the change went through. With an
    operation type in running, that change instead goes through once it was polled that often."""

    def __init__(self, boot_disk, detach_error=None, late_detach_error=None, attach_error=None,
                 late_attach_error=None, running=None, check_error=None):
        self.running = running or {}
        self.pending = {}
        self.check_error = None
        self.swap_check_error = check_error
        self.boot_disk = boot_disk
        self.detach_error = detach_error
        self.late_detach_error = late_detach_error
        self.attach_error = attach_error
        self.late_attach_error = late_attach_error
        self.calls = []
        self.cloud = MagicMock()
        self.cloud.name = "gcp"
        self.cloud.get_admin.return_value.get_instances.side_effect = self._get_instances
        self.cloud.get_admin.return_value.waiter.get_in_progress_operation.side_effect = (
            self._get_in_progress_operation)
        self.cloud.get_disk.side_effect = self._get_disk
        self.cloud.unmount_disk.side_effect = self._unmount_disk
        self.cloud.mount_disk.side_effect = self._mount_disk
        self.cloud.start_instance.side_effect = (
            lambda *args: self.calls.append("start {}".format(self.boot_disk)))

    def swap(self, recorded_root=None):
        """Swaps the boot disk to disk "new". Returns the error raised, if any."""
        method = object.__new__(GcpReplaceRootVolumeMethod)
        method.cloud = self.cloud
        args = SimpleNamespace(search_pattern="yb-n1", zone="z", node_uuid=None,
                               replacement_disk="projects/p/zones/z/disks/new",
                               original_root_volume=recorded_root, boot_script=None)
        host_info = method._host_info_with_current_root_volume(args, self._get_instances())
        self.check_error = self.swap_check_error
        with patch.object(GcpReplaceRootVolumeMethod, "get_server_ports_to_check",
                          return_value=[22]), patch("ybops.utils.time.sleep"):
            try:
                method._replace_root_volume(args, *host_info)
            except Exception as e:
                return e

    def _get_in_progress_operation(self, zone, instance, operation_type):
        if self.check_error:
            raise self.check_error
        if operation_type not in self.pending:
            return None
        self.running[operation_type] -= 1
        if self.running[operation_type] > 0:
            return "1"
        self.boot_disk = self.pending.pop(operation_type)
        self.calls.append("{} done".format(operation_type[:6]))
        return None

    def _get_instances(self, *args, **kwargs):
        if self.check_error:
            raise self.check_error
        return {
            "private_ip": "192.0.2.1",
            "root_volume": GCP_DISK_URL.format(self.boot_disk) if self.boot_disk else None,
            "root_volume_device_name": "persistent-disk-0" if self.boot_disk else None,
        }

    def _get_disk(self, host_info, device_name, args):
        if self.boot_disk and device_name == "persistent-disk-0":
            return {"status": "READY", "users": ["yb-n1"]}

    def _unmount_disk(self, host_info, device_name):
        self.calls.append("detach {}".format(self.boot_disk))
        error, self.detach_error = self.detach_error, None
        if error:
            if "detachDisk" in self.running:
                self.pending["detachDisk"] = None
            raise error
        if not self.boot_disk:
            raise RuntimeError("No attached disk found with device name")
        self.boot_disk = None
        error, self.late_detach_error = self.late_detach_error, None
        if error:
            raise error

    def _mount_disk(self, host_info, body):
        name = body["source"].split("/")[-1]
        self.calls.append("attach {}".format(name))
        if self.boot_disk:
            raise RuntimeError("Instance already has a boot disk")
        if name == "new" and self.attach_error:
            if "attachDisk" in self.running:
                self.pending["attachDisk"] = "new"
            raise self.attach_error
        self.boot_disk = name
        if name == "new" and self.late_attach_error:
            raise self.late_attach_error
