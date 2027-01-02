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

from oci.core.models import LaunchInstanceDetails
from oci.exceptions import ServiceError

from ybops.cloud.oci.cloud import OciCloud
from ybops.cloud.oci.method import (
    OciChangeInstanceTypeMethod,
    OciCreateInstancesMethod,
    OciResumeInstancesMethod,
)
from ybops.cloud.oci.utils import OCI_INSTANCE_RUNNING, OCI_INSTANCE_STOPPED, OciCloudAdmin
from ybops.common.exceptions import YBOpsRuntimeError

INSTANCE_ID = "ocid1.instance.oc1..node"
RESERVATION_ID = "ocid1.capacityreservation.oc1..res1"
CUSTOMER_RESERVATION_ID = "ocid1.capacityreservation.oc1..customer"


def new_admin():
    admin = object.__new__(OciCloudAdmin)
    admin._compute_client = MagicMock()
    admin._network_client = MagicMock()
    admin._compartment_id = "ocid1.compartment.oc1..yb"
    admin.set_region = MagicMock()
    admin.resolve_availability_domain = MagicMock(side_effect=lambda ad: ad)
    admin._network_client.get_subnet.return_value.data = SimpleNamespace(dns_label=None)
    admin._compute_client.launch_instance.return_value.data = SimpleNamespace(id=INSTANCE_ID)
    admin._compute_client.get_instance.return_value.data = instance(OCI_INSTANCE_STOPPED)
    admin._wait_for_instance_state = MagicMock()
    admin._wait_for_instance_network = MagicMock(return_value={"id": INSTANCE_ID})
    return admin


def instance(lifecycle_state, capacity_reservation_id=None):
    return SimpleNamespace(id=INSTANCE_ID, lifecycle_state=lifecycle_state,
                           capacity_reservation_id=capacity_reservation_id)


def service_error(status):
    return ServiceError(status=status, code="Conflict", headers={}, message="busy")


def added_flags(method_cls):
    method = object.__new__(method_cls)
    method.parser = MagicMock()
    method.cloud = MagicMock()
    method.required_host = True
    method.add_extra_args()
    return {c.args[0] for c in method.parser.add_argument.call_args_list if c.args}


def launch(admin, **kwargs):
    admin.create_instance(
        region="us-ashburn-1", availability_domain="Uocm:US-ASHBURN-AD-1",
        subnet_id="ocid1.subnet.oc1..s", instance_name="yb-n1", shape="VM.Standard2.4",
        server_type="cluster-server", image_id="ocid1.image.oc1..i", num_volumes=0,
        volume_size=100, **kwargs)
    (details,), _ = admin._compute_client.launch_instance.call_args
    return details


class TestLaunchIntoCapacityReservation(TestCase):
    def test_create_accepts_capacity_reservation_flag(self):
        self.assertIn("--capacity_reservation", added_flags(OciCreateInstancesMethod))

    def test_plain_launch_sets_reservation(self):
        details = launch(new_admin(), capacity_reservation_id=RESERVATION_ID)
        self.assertEqual(RESERVATION_ID, details.capacity_reservation_id)

    def test_plain_launch_without_reservation(self):
        self.assertIsNone(launch(new_admin()).capacity_reservation_id)

    def test_keeps_reservation_from_instance_configuration(self):
        admin = new_admin()
        admin.get_instance_configuration_launch_details = MagicMock()
        admin._build_launch_details_from_instance_configuration = MagicMock(
            return_value=LaunchInstanceDetails(capacity_reservation_id=CUSTOMER_RESERVATION_ID))

        details = launch(
            admin, capacity_reservation_id=RESERVATION_ID,
            instance_template="ocid1.instanceconfiguration.oc1..ic")

        self.assertEqual(CUSTOMER_RESERVATION_ID, details.capacity_reservation_id)

    def test_instance_configuration_without_reservation_takes_yba_reservation(self):
        admin = new_admin()
        admin.get_instance_configuration_launch_details = MagicMock()
        admin._build_launch_details_from_instance_configuration = MagicMock(
            return_value=LaunchInstanceDetails())

        details = launch(
            admin, capacity_reservation_id=RESERVATION_ID,
            instance_template="ocid1.instanceconfiguration.oc1..ic")

        self.assertEqual(RESERVATION_ID, details.capacity_reservation_id)


class TestStartIntoCapacityReservation(TestCase):
    def setUp(self):
        self.cloud = object.__new__(OciCloud)
        self.admin = MagicMock()
        self.admin.get_instances.return_value = None
        self.cloud.get_admin = MagicMock(return_value=self.admin)
        self.host_info = {"id": INSTANCE_ID, "name": "yb-n1"}

    def test_set_capacity_reservation_waits_until_association_lands(self):
        admin = new_admin()

        admin.set_capacity_reservation(INSTANCE_ID, RESERVATION_ID)

        admin._compute_client.update_instance.assert_called_once()
        admin._wait_for_instance_state.assert_called_once()
        args, kwargs = admin._wait_for_instance_state.call_args
        self.assertEqual((INSTANCE_ID, OCI_INSTANCE_STOPPED), args)
        ready = kwargs["ready_check"]
        self.assertTrue(ready(SimpleNamespace(capacity_reservation_id=RESERVATION_ID)))
        self.assertFalse(ready(SimpleNamespace(capacity_reservation_id=None)))

    def test_set_capacity_reservation_leaves_instance_in_another_reservation(self):
        admin = new_admin()
        current = instance(OCI_INSTANCE_STOPPED, CUSTOMER_RESERVATION_ID)
        admin._compute_client.get_instance.return_value.data = current

        self.assertIs(current, admin.set_capacity_reservation(INSTANCE_ID, RESERVATION_ID))

        admin._compute_client.update_instance.assert_not_called()
        admin._wait_for_instance_state.assert_not_called()

    def test_moves_stopped_instance_into_reservation_before_start(self):
        self.admin.get_instance.return_value = SimpleNamespace(
            lifecycle_state=OCI_INSTANCE_STOPPED)

        self.cloud.start_instance(self.host_info, [22], RESERVATION_ID)

        self.assertEqual(
            [call.set_capacity_reservation(INSTANCE_ID, RESERVATION_ID),
             call.start_instance(INSTANCE_ID)],
            [c for c in self.admin.mock_calls
             if c[0] in ("set_capacity_reservation", "start_instance")])

    @patch("ybops.cloud.oci.utils.time.sleep")
    def test_set_capacity_reservation_waits_for_other_instances_to_join(self, sleep):
        admin = new_admin()
        admin._compute_client.update_instance.side_effect = [
            service_error(409), service_error(409), MagicMock()]

        admin.set_capacity_reservation(INSTANCE_ID, RESERVATION_ID)

        self.assertEqual(3, admin._compute_client.update_instance.call_count)
        self.assertEqual(2, sleep.call_count)
        admin._wait_for_instance_state.assert_called_once()

    @patch("ybops.cloud.oci.utils.CAPACITY_RESERVATION_JOIN_TIMEOUT_SECONDS", 0)
    @patch("ybops.cloud.oci.utils.time.sleep")
    def test_set_capacity_reservation_gives_up_at_timeout(self, sleep):
        admin = new_admin()
        admin._compute_client.update_instance.side_effect = service_error(409)

        with self.assertRaises(ServiceError):
            admin.set_capacity_reservation(INSTANCE_ID, RESERVATION_ID)

        sleep.assert_not_called()

    @patch("ybops.cloud.oci.utils.time.sleep")
    def test_set_capacity_reservation_does_not_retry_other_errors(self, sleep):
        admin = new_admin()
        admin._compute_client.update_instance.side_effect = service_error(404)

        with self.assertRaises(ServiceError):
            admin.set_capacity_reservation(INSTANCE_ID, RESERVATION_ID)

        admin._compute_client.update_instance.assert_called_once()
        sleep.assert_not_called()

    def test_set_capacity_reservation_refuses_running_instance(self):
        admin = new_admin()
        admin._compute_client.get_instance.return_value.data = instance(OCI_INSTANCE_RUNNING)

        with self.assertRaises(YBOpsRuntimeError):
            admin.set_capacity_reservation(INSTANCE_ID, RESERVATION_ID)

        admin._compute_client.update_instance.assert_not_called()

    def test_running_instance_is_not_moved_into_reservation(self):
        self.admin.get_instance.return_value = SimpleNamespace(
            lifecycle_state=OCI_INSTANCE_RUNNING)

        self.cloud.start_instance(self.host_info, [22], RESERVATION_ID)

        self.admin.set_capacity_reservation.assert_not_called()
        self.admin.start_instance.assert_not_called()

    def test_running_instance_without_reservation_is_left_alone(self):
        self.admin.get_instance.return_value = SimpleNamespace(
            lifecycle_state=OCI_INSTANCE_RUNNING)

        self.cloud.start_instance(self.host_info, [22])

        self.admin.set_capacity_reservation.assert_not_called()
        self.admin.start_instance.assert_not_called()

    def test_stop_leaves_reservation_yba_did_not_create(self):
        # stop_instance takes no reservation flag. Pause, resize, OS upgrade, and hard reboot
        # all come through here whether yb.task.enable_capacity_reservation_oci is on or off.
        foreign_reservation = "ocid1.capacityreservation.oc1..customer"
        for lifecycle_state, reservation_id in (
                (OCI_INSTANCE_RUNNING, foreign_reservation),
                (OCI_INSTANCE_RUNNING, RESERVATION_ID),
                (OCI_INSTANCE_STOPPED, foreign_reservation)):
            self.admin.reset_mock()
            self.admin.get_instance.return_value = SimpleNamespace(
                lifecycle_state=lifecycle_state, capacity_reservation_id=reservation_id)

            self.cloud.stop_instance(self.host_info)

            expected = [call.get_instance(INSTANCE_ID)]
            if lifecycle_state == OCI_INSTANCE_RUNNING:
                expected.append(call.stop_instance(INSTANCE_ID))
            self.assertEqual(expected, self.admin.mock_calls)

    def test_resume_and_resize_accept_capacity_reservation_flag(self):
        self.assertIn("--capacity_reservation", added_flags(OciResumeInstancesMethod))
        self.assertIn("--capacity_reservation", added_flags(OciChangeInstanceTypeMethod))

    def test_resume_passes_reservation(self):
        method = object.__new__(OciResumeInstancesMethod)
        method.cloud = MagicMock()
        method.cloud.get_host_info.return_value = self.host_info
        method.update_extra_vars_with_args = MagicMock()
        method.get_server_ports_to_check = MagicMock(return_value=[22])

        method.callback(SimpleNamespace(search_pattern="yb-n1",
                                        capacity_reservation=RESERVATION_ID))

        method.cloud.start_instance.assert_called_once_with(
            self.host_info, [22], RESERVATION_ID)


class TestResizeIntoCapacityReservation(TestCase):
    def test_shape_update_sets_reservation(self):
        admin = new_admin()
        admin._wait_for_instance_state = MagicMock()

        admin.change_instance_type(
            INSTANCE_ID, "VM.Standard2.8", capacity_reservation_id=RESERVATION_ID)

        (instance_id, details), _ = admin._compute_client.update_instance.call_args
        self.assertEqual(INSTANCE_ID, instance_id)
        self.assertEqual("VM.Standard2.8", details.shape)
        self.assertEqual(RESERVATION_ID, details.capacity_reservation_id)

    @patch("ybops.cloud.oci.utils.time.sleep")
    def test_resize_waits_for_other_instances_to_join(self, sleep):
        admin = new_admin()
        admin._compute_client.update_instance.side_effect = [service_error(409), MagicMock()]

        admin.change_instance_type(
            INSTANCE_ID, "VM.Standard2.8", capacity_reservation_id=RESERVATION_ID)

        self.assertEqual(2, admin._compute_client.update_instance.call_count)
        sleep.assert_called_once()

    def test_resize_leaves_instance_in_another_reservation(self):
        admin = new_admin()
        admin._compute_client.get_instance.return_value.data = instance(
            OCI_INSTANCE_STOPPED, CUSTOMER_RESERVATION_ID)

        admin.change_instance_type(
            INSTANCE_ID, "VM.Standard2.8", capacity_reservation_id=RESERVATION_ID)

        (_, details), _ = admin._compute_client.update_instance.call_args
        self.assertEqual("VM.Standard2.8", details.shape)
        self.assertIsNone(details.capacity_reservation_id)
        _args, kwargs = admin._wait_for_instance_state.call_args
        self.assertTrue(kwargs["ready_check"](SimpleNamespace(
            shape="VM.Standard2.8", capacity_reservation_id=CUSTOMER_RESERVATION_ID)))

    def test_resize_waits_for_reservation_and_flex_config(self):
        admin = new_admin()

        admin.change_instance_type(
            INSTANCE_ID, "VM.Standard.E4.Flex", ocpus=4, memory_in_gbs=32,
            capacity_reservation_id=RESERVATION_ID)

        _args, kwargs = admin._wait_for_instance_state.call_args
        ready = kwargs["ready_check"]
        matching = SimpleNamespace(
            shape="VM.Standard.E4.Flex", capacity_reservation_id=RESERVATION_ID,
            shape_config=SimpleNamespace(ocpus=4, memory_in_gbs=32))
        self.assertTrue(ready(matching))
        self.assertFalse(ready(SimpleNamespace(
            shape="VM.Standard.E4.Flex", capacity_reservation_id=None,
            shape_config=SimpleNamespace(ocpus=4, memory_in_gbs=32))))
        self.assertFalse(ready(SimpleNamespace(
            shape="VM.Standard.E4.Flex", capacity_reservation_id=RESERVATION_ID,
            shape_config=SimpleNamespace(ocpus=2, memory_in_gbs=32))))

    def test_resize_method_passes_reservation(self):
        method = object.__new__(OciChangeInstanceTypeMethod)
        method.cloud = MagicMock()
        host_info = {"id": INSTANCE_ID}

        method._change_instance_type(
            SimpleNamespace(instance_type="VM.Standard2.8", ocpus=None, memory_in_gbs=None,
                            capacity_reservation=RESERVATION_ID),
            host_info)

        method.cloud.change_instance_type.assert_called_once_with(
            host_info, "VM.Standard2.8", ocpus=None, memory_in_gbs=None,
            capacity_reservation=RESERVATION_ID)
