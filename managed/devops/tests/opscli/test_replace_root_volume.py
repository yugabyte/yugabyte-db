#!/bin/python3

import socket
from types import SimpleNamespace
from unittest import TestCase
from unittest.mock import MagicMock, call, patch

from botocore.exceptions import ClientError
from ybops.cloud.aws.cloud import AwsCloud
from ybops.cloud.aws.method import AwsReplaceRootVolumeMethod
from ybops.cloud.azure.method import AzureReplaceRootVolumeMethod
from ybops.cloud.gcp.method import GcpReplaceRootVolumeMethod, _is_same_disk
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

    def _swap_with_failed_reattach(self, old_root_states):
        """Both attaches go through before an error. The old root then shows each of the given
        states in turn, and the last one from then on. None is a failed read."""
        state = {"vol-old": "attached", "vol-new": "available"}
        cloud = self._aws_cloud_with_volume_states(
            state, lambda host_info, volume: state.update({volume: "available"}))
        get_disk = cloud.get_disk.side_effect
        reattached = []

        def get_disk_after_reattach(host_info, volume, args):
            if volume == "vol-old" and reattached:
                state[volume] = (old_root_states.pop(0) if len(old_root_states) > 1
                                 else old_root_states[0])
                if state[volume] is None:
                    raise RuntimeError("could not read the volume")
            return get_disk(host_info, volume, args)

        def mount_disk(host_info, volume, label):
            state[volume] = "attached"
            if volume == "vol-old":
                reattached.append(volume)
            raise RuntimeError("setting DeleteOnTermination on {} failed".format(volume))
        cloud.get_disk.side_effect = get_disk_after_reattach
        cloud.mount_disk.side_effect = mount_disk
        with patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check",
                          return_value=[22]), patch("ybops.utils.time.sleep"):
            with self.assertRaises(Exception) as raised:
                self._aws_method(cloud)._replace_root_volume(
                    self._swap_args(), {"id": "i-1"}, "vol-old")
        return cloud, str(raised.exception)

    def test_aws_failed_reattach_that_attached_the_root_starts_the_instance(self):
        cloud, error = self._swap_with_failed_reattach(["attached"])

        self.assertEqual(error, "setting DeleteOnTermination on vol-new failed")
        cloud.start_instance.assert_called_once()

    def test_aws_failed_reattach_still_in_flight_waits_then_starts_the_instance(self):
        cloud, error = self._swap_with_failed_reattach(["attaching", None, "attaching", "attached"])

        self.assertEqual(error, "setting DeleteOnTermination on vol-new failed")
        cloud.start_instance.assert_called_once()

    def test_aws_unknown_root_after_a_failed_reattach_leaves_the_instance_stopped(self):
        for states in (["attaching"], [None]):
            with self.subTest(states=states):
                cloud, error = self._swap_with_failed_reattach(states)

                self.assertIn("vol-new failed", error)
                self.assertIn("vol-old failed", error)
                cloud.start_instance.assert_not_called()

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

    def _fail_first_read_after(self, cloud, method_name):
        """Makes the first get_disk after the first call of the given cloud method fail."""
        get_disk = cloud.get_disk.side_effect
        failed = []

        def flaky_get_disk(host_info, volume, args):
            if getattr(cloud, method_name).called and not failed:
                failed.append(volume)
                raise RuntimeError("could not read the volume")
            return get_disk(host_info, volume, args)
        cloud.get_disk.side_effect = flaky_get_disk
        return failed

    @patch("ybops.cloud.common.method.time.sleep")
    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_read_does_not_end_the_wait_for_a_detach(self, _, sleep):
        state = {"vol-old": "attached", "vol-new": "available"}

        def unmount_disk(host_info, volume):
            state[volume] = "detaching"
            raise RuntimeError("detach failed")
        cloud = self._aws_cloud_with_volume_states(state, unmount_disk)
        failed_reads = self._fail_first_read_after(cloud, "unmount_disk")
        # Still detaching when the read that failed is repeated.
        sleep.side_effect = lambda seconds: (
            state.update({"vol-old": "available"}) if sleep.call_count == 2 else None)
        started_with = []
        cloud.start_instance.side_effect = lambda *args: started_with.append(state["vol-old"])

        with self.assertRaisesRegex(RuntimeError, "detach failed"):
            self._aws_method(cloud)._replace_root_volume(
                self._swap_args(), {"id": "i-1"}, "vol-old")

        self.assertEqual(failed_reads, ["vol-old"])
        self.assertEqual(sleep.call_count, 2)
        cloud.mount_disk.assert_called_once_with({"id": "i-1", "root_device_name": "/dev/sda1"},
                                                 "vol-old", "/dev/sda1")
        self.assertEqual(started_with, ["attached"])

    @patch("ybops.cloud.common.method.time.sleep")
    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_read_after_a_rejected_detach_still_starts_the_instance(self, _, sleep):
        state = {"vol-old": "attached", "vol-new": "available"}
        cloud = self._aws_cloud_with_volume_states(state, RuntimeError("detach rejected"))
        failed_reads = self._fail_first_read_after(cloud, "unmount_disk")

        with self.assertRaisesRegex(RuntimeError, "detach rejected"):
            self._aws_method(cloud)._replace_root_volume(
                self._swap_args(), {"id": "i-1"}, "vol-old")

        self.assertEqual(failed_reads, ["vol-old"])
        cloud.mount_disk.assert_not_called()
        cloud.start_instance.assert_called_once()

    @patch("ybops.cloud.common.method.time.sleep")
    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_unknown_root_after_a_failed_detach_leaves_the_instance_stopped(self, _, sleep):
        cloud = MagicMock()
        cloud.name = "aws"
        cloud.unmount_disk.side_effect = RuntimeError("detach failed")
        cloud.mount_disk.side_effect = RuntimeError("volume is in use")
        cloud.get_disk.side_effect = RuntimeError("could not read the volume")

        with self.assertRaisesRegex(YBOpsRuntimeError, "detach failed.*volume is in use"):
            self._aws_method(cloud)._replace_root_volume(
                self._swap_args(), {"id": "i-1"}, "vol-old")

        cloud.start_instance.assert_not_called()

    @patch("ybops.cloud.common.method.time.sleep")
    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_read_does_not_end_the_wait_for_an_attach(self, _, sleep):
        state = {"vol-old": "attached", "vol-new": "available"}

        def unmount_disk(host_info, volume):
            if state[volume] == "attaching":
                raise RuntimeError("volume is attaching")
            state[volume] = "available"
        cloud = self._aws_cloud_with_volume_states(state, unmount_disk)

        def mount_disk(host_info, volume, label):
            if volume == "vol-new":
                state[volume] = "attaching"
                raise RuntimeError("attach failed")
            if state["vol-new"] != "available":
                raise RuntimeError("device {} already in use".format(label))
            state[volume] = "attached"
        cloud.mount_disk.side_effect = mount_disk
        failed_reads = self._fail_first_read_after(cloud, "mount_disk")
        sleep.side_effect = lambda seconds: state.update({"vol-new": "attached"})

        with self.assertRaisesRegex(RuntimeError, "attach failed"):
            self._aws_method(cloud)._replace_root_volume(
                self._swap_args(), {"id": "i-1"}, "vol-old")

        self.assertEqual(failed_reads, ["vol-new"])
        self.assertEqual(state, {"vol-old": "attached", "vol-new": "available"})
        cloud.start_instance.assert_called_once()

    @patch("ybops.cloud.common.method.time.sleep")
    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_read_does_not_hide_a_replacement_left_attached(self, _, sleep):
        state = {"vol-old": "attached", "vol-new": "available"}
        cloud = self._aws_cloud_with_volume_states(
            state, lambda host_info, volume: state.update({volume: "available"}))

        def mount_disk(host_info, volume, label):
            if volume == "vol-new":
                state[volume] = "attached"
                raise RuntimeError("attach waiter failed")
            if state["vol-new"] != "available":
                raise RuntimeError("device {} already in use".format(label))
            state[volume] = "attached"
        cloud.mount_disk.side_effect = mount_disk
        get_disk = cloud.get_disk.side_effect
        reads = []

        def flaky_get_disk(host_info, volume, args):
            if cloud.mount_disk.called:
                reads.append(volume)
                # The first read ends the wait for the attach.
                if len(reads) == 2:
                    raise RuntimeError("could not read the volume")
            return get_disk(host_info, volume, args)
        cloud.get_disk.side_effect = flaky_get_disk

        with self.assertRaisesRegex(RuntimeError, "attach waiter failed"):
            self._aws_method(cloud)._replace_root_volume(
                self._swap_args(), {"id": "i-1"}, "vol-old")

        self.assertEqual(state, {"vol-old": "attached", "vol-new": "available"})
        cloud.start_instance.assert_called_once()

    @patch("ybops.cloud.common.method.time.sleep")
    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_missing_replacement_is_not_waited_for(self, _, sleep):
        state = {"vol-old": "attached"}
        cloud = self._aws_cloud_with_volume_states(
            state, lambda host_info, volume: state.update({volume: "available"}))
        get_disk = cloud.get_disk.side_effect
        cloud.get_disk.side_effect = lambda host_info, volume, args: (
            get_disk(host_info, volume, args) if volume in state else None)

        def mount_disk(host_info, volume, label):
            if volume not in state:
                raise RuntimeError("volume not found")
            state[volume] = "attached"
        cloud.mount_disk.side_effect = mount_disk

        with self.assertRaisesRegex(RuntimeError, "volume not found"):
            self._aws_method(cloud)._replace_root_volume(
                self._swap_args(), {"id": "i-1"}, "vol-old")

        sleep.assert_not_called()
        self.assertEqual(state, {"vol-old": "attached"})
        cloud.start_instance.assert_called_once()

    def _retry_finished_aws_swap(self, delete_on_termination):
        cloud = MagicMock()
        cloud.name = "aws"
        cloud.get_disk.return_value = {
            "State": "in-use",
            "Attachments": [{"InstanceId": "i-1", "State": "attached",
                             "DeleteOnTermination": delete_on_termination}]}
        with patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check",
                          return_value=[22]):
            self._aws_method(cloud)._replace_root_volume(
                self._swap_args(), {"id": "i-1"}, "vol-new")
        return cloud

    def test_aws_swap_that_is_already_done_only_starts_the_instance(self):
        cloud = self._retry_finished_aws_swap(delete_on_termination=True)

        cloud.unmount_disk.assert_not_called()
        cloud.mount_disk.assert_not_called()
        cloud.start_instance.assert_called_once()

    def test_aws_swap_that_did_not_set_delete_on_termination_is_repeated(self):
        cloud = self._retry_finished_aws_swap(delete_on_termination=False)

        cloud.unmount_disk.assert_called_once()
        cloud.start_instance.assert_called_once()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_repeat_of_a_swap_attaches_the_recorded_root(self, _):
        # No DeleteOnTermination on the replacement, so the swap is repeated.
        state = {"vol-old": "available", "vol-new": "attached"}
        cloud = self._aws_cloud_with_volume_states(
            state, lambda host_info, volume: state.update({volume: "available"}))

        def mount_disk(host_info, volume, label):
            if volume == "vol-new":
                raise RuntimeError("attach failed")
            state[volume] = "attached"
        cloud.mount_disk.side_effect = mount_disk
        args = self._swap_args()
        args.original_root_volume = "vol-old"

        with self.assertRaisesRegex(RuntimeError, "attach failed"):
            self._aws_method(cloud)._replace_root_volume(args, {"id": "i-1"}, "vol-new")

        self.assertEqual(state, {"vol-old": "attached", "vol-new": "available"})
        cloud.start_instance.assert_called_once()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_rejected_detach_in_a_repeated_swap_starts_the_instance_on_its_root(self, _):
        state = {"vol-old": "available", "vol-new": "attached"}
        cloud = self._aws_cloud_with_volume_states(state, RuntimeError("detach rejected"))
        args = self._swap_args()
        args.original_root_volume = "vol-old"

        with self.assertRaisesRegex(RuntimeError, "detach rejected"):
            self._aws_method(cloud)._replace_root_volume(args, {"id": "i-1"}, "vol-new")

        cloud.mount_disk.assert_not_called()
        cloud.start_instance.assert_called_once()

    @patch("ybops.cloud.aws.cloud.boto3.client")
    def test_aws_get_disk_tells_a_missing_volume_from_one_it_cannot_read(self, client):
        def error(code):
            return ClientError({"Error": {"Code": code}}, "DescribeVolumes")
        cloud = object.__new__(AwsCloud)
        host_info = {"id": "i-1", "region": "us-west-2"}
        describe_volumes = client.return_value.describe_volumes

        describe_volumes.side_effect = error("InvalidVolume.NotFound")
        self.assertIsNone(cloud.get_disk(host_info, "vol-1", None))
        describe_volumes.side_effect = error("RequestLimitExceeded")
        with self.assertRaises(ClientError):
            cloud.get_disk(host_info, "vol-1", None)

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

    def test_gcp_failed_reattach_that_attached_the_root_starts_the_instance(self):
        gcp = FakeGcpInstance("yb-n1", attach_error=RuntimeError("attach failed"),
                              late_reattach_error=RuntimeError("setting auto-delete failed"))

        self.assertEqual("attach failed", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach new", "attach yb-n1",
                                     "start yb-n1"])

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
        # Part of the attach, as nothing after it runs here.
        self.assertTrue(gcp.cloud.mount_disk.call_args.args[1]["autoDelete"])

    def test_gcp_failed_status_read_does_not_end_the_wait_for_a_detach(self):
        gcp = FakeGcpInstance("yb-n1", detach_error=RuntimeError("detach failed"),
                              running={"detachDisk": 3}, status_read_failures=1)

        self.assertIn("detach failed", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "detach done", "attach yb-n1",
                                     "start yb-n1"])

    def test_gcp_failed_status_read_does_not_end_the_wait_for_an_attach(self):
        gcp = FakeGcpInstance("yb-n1", attach_error=RuntimeError("attach failed"),
                              running={"attachDisk": 3}, status_read_failures=1)

        self.assertIn("attach failed", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach new", "attach done", "detach new",
                                     "attach yb-n1", "start yb-n1"])

    def test_gcp_failed_status_read_after_a_rejected_detach_still_starts_the_instance(self):
        gcp = FakeGcpInstance("yb-n1", detach_error=RuntimeError("detach rejected"),
                              status_read_failures=1)

        self.assertIn("detach rejected", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "start yb-n1"])

    def test_gcp_unknown_root_after_a_failed_detach_leaves_the_instance_stopped(self):
        gcp = FakeGcpInstance("yb-n1", detach_error=RuntimeError("detach failed"),
                              running={"detachDisk": 3}, check_error=RuntimeError("list failed"))

        self.assertIn("detach failed", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach yb-n1"])

    def test_gcp_swap_that_is_already_done_only_starts_the_instance(self):
        gcp = FakeGcpInstance("new", attach_error=RuntimeError("attach failed"))

        self.assertIsNone(gcp.swap("projects/p/zones/z/disks/yb-n1"))
        self.assertEqual(gcp.calls, ["start new"])

    def test_gcp_swap_whose_attach_is_still_running_is_done_once_it_finishes(self):
        gcp = FakeGcpInstance("new", running={"attachDisk": 3})
        gcp.pending["attachDisk"] = "new"

        self.assertIsNone(gcp.swap(GCP_DISK_URL.format("yb-n1")))
        self.assertEqual(gcp.calls, ["attach done", "start new"])

    def test_gcp_swap_whose_running_attach_then_fails_is_repeated(self):
        # The instance lists the disk while the attach runs, and has no root once it failed.
        gcp = FakeGcpInstance("new", running={"attachDisk": 3})
        gcp.pending["attachDisk"] = None

        self.assertIsNone(gcp.swap(GCP_DISK_URL.format("yb-n1")))
        self.assertEqual(gcp.calls, ["attach done", "attach new", "start new"])

    def test_gcp_failed_repeat_of_a_swap_attaches_the_recorded_root(self):
        gcp = FakeGcpInstance("new", running={"attachDisk": 3},
                              attach_error=RuntimeError("attach failed"))
        gcp.pending["attachDisk"] = None

        self.assertIn("attach failed", str(gcp.swap(GCP_DISK_URL.format("yb-n1"))))
        self.assertEqual(gcp.calls, ["attach done", "attach new", "attach done", "detach new",
                                     "attach yb-n1", "start yb-n1"])

    def test_gcp_rejected_detach_in_a_repeated_swap_starts_the_instance_on_its_root(self):
        gcp = FakeGcpInstance("new", detach_error=RuntimeError("detach rejected"))
        with patch.object(GcpReplaceRootVolumeMethod, "_is_swap_done", return_value=False):
            error = gcp.swap(GCP_DISK_URL.format("yb-n1"))

        self.assertIn("detach rejected", str(error))
        self.assertEqual(gcp.calls, ["detach new", "start new"])

    def test_gcp_failed_read_does_not_hide_a_replacement_left_attached(self):
        gcp = FakeGcpInstance("yb-n1", late_attach_error=RuntimeError("waiter failed"),
                              instance_read_failures=1)

        self.assertIn("waiter failed", str(gcp.swap()))
        self.assertEqual(gcp.calls, ["detach yb-n1", "attach new", "detach new",
                                     "attach yb-n1", "start yb-n1"])

    def test_gcp_disk_urls_are_the_same_disk_only_if_the_whole_path_matches(self):
        path = "projects/p/zones/z/disks/a1"

        self.assertTrue(_is_same_disk(GCP_DISK_URL.format("a1"), path))
        self.assertFalse(_is_same_disk(GCP_DISK_URL.format("b1"), path))
        self.assertFalse(_is_same_disk("disks/b1", "disks/a1"))
        self.assertFalse(_is_same_disk("disks/a1", path))
        self.assertTrue(_is_same_disk("disks/a1", "disks/a1"))
        self.assertFalse(_is_same_disk(None, path))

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
    """Instance yb-n1 with one boot slot. The given errors are raised by the first detach, by
    attaching the replacement, disk "new", and by attaching any other disk (reattach); the late
    ones after the change went through. With an
    operation type in running, that change instead goes through once it was polled that often.
    The first status_read_failures reads of the operations after an error can't be made, and the
    first instance_read_failures reads of the instance."""

    def __init__(self, boot_disk, detach_error=None, late_detach_error=None, attach_error=None,
                 late_attach_error=None, late_reattach_error=None, running=None, check_error=None,
                 status_read_failures=0, instance_read_failures=0):
        self.status_read_failures = status_read_failures
        self.instance_read_failures = instance_read_failures
        self.failed = False
        self.running = running or {}
        self.pending = {}
        self.check_error = None
        self.swap_check_error = check_error
        self.boot_disk = boot_disk
        self.detach_error = detach_error
        self.late_detach_error = late_detach_error
        self.attach_error = attach_error
        self.late_attach_error = late_attach_error
        self.late_reattach_error = late_reattach_error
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
        if self.failed and self.status_read_failures:
            self.status_read_failures -= 1
            raise RuntimeError("could not list the operations")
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
        if self.failed and self.instance_read_failures:
            self.instance_read_failures -= 1
            raise RuntimeError("could not read the instance")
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
            self.failed = True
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
            self.failed = True
            if "attachDisk" in self.running:
                self.pending["attachDisk"] = "new"
            raise self.attach_error
        self.boot_disk = name
        if name == "new" and self.late_attach_error:
            self.failed = True
            raise self.late_attach_error
        if name != "new" and self.late_reattach_error:
            raise self.late_reattach_error
