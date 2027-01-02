#!/usr/bin/env python
#
# Copyright 2019 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

import json
import logging

from ybops.cloud.common.method import (AbstractInstancesMethod, AbstractAccessMethod,
                                       AbstractMethod, UpdateMountedDisksMethod,
                                       UpdateDiskMethod,
                                       ChangeInstanceTypeMethod, CreateInstancesMethod,
                                       CreateRootVolumesMethod, DestroyInstancesMethod,
                                       ProvisionInstancesMethod, ReplaceRootVolumeMethod,
                                       DeleteRootVolumesMethod, HardRebootInstancesMethod)
from ybops.cloud.gcp.utils import GCP_PERSISTENT, GCP_SCRATCH, GCP_HYPERDISK_BALANCED, \
    GCP_HYPERDISK_EXTREME, get_instance_template_to_read
from ybops.common.exceptions import YBOpsRuntimeError, get_exception_message
from ybops.utils.ssh import format_rsa_key, validated_key_file


class GcpReplaceRootVolumeMethod(ReplaceRootVolumeMethod):
    def __init__(self, base_command):
        super(GcpReplaceRootVolumeMethod, self).__init__(base_command)

    def _mount_root_volume(self, args, volume):
        self.cloud.mount_disk(args, {
            "boot": True,
            "autoDelete": True,
            "source": volume
        })

    def _host_info_with_current_root_volume(self, args, host_info):
        args.private_ip = host_info["private_ip"]
        # Detaching takes the device name, and attaching back takes the disk URL. When a swap is
        # repeated, the root is the replacement, so the recorded one is kept.
        root = host_info.get("root_volume")
        recorded = getattr(args, "original_root_volume", None)
        if not recorded or (root and not _is_same_disk(root, args.replacement_disk)):
            args.original_root_volume = root
        return (vars(args), host_info.get("root_volume_device_name"))

    def _original_root_volume(self, args, current_root_volume):
        return args.original_root_volume

    def _get_instance(self, args):
        instance = self.cloud.get_admin().get_instances(
            args.zone, args.search_pattern, node_uuid=getattr(args, "node_uuid", None))
        if not instance:
            raise YBOpsRuntimeError("Instance {} not found".format(args.search_pattern))
        return instance

    def _is_swap_done(self, args, host_info, current_root_volume):
        # GCP doesn't document whether an instance lists a disk that is still being attached, so
        # this looks again once the earlier run's attach has ended.
        volume = args.replacement_disk
        return (self._check(self._is_disk_mounted, host_info, volume, args)
                and self._wait_while(self._is_disk_mounting, host_info, volume, args)
                and self._check(self._is_disk_mounted, host_info, volume, args))

    def _is_operation_running(self, args, operation_type):
        return self.cloud.get_admin().waiter.get_in_progress_operation(
            args.zone, args.search_pattern, operation_type) is not None

    # get_disk finds a disk only by device name and only while it is attached, so these read the
    # instance's boot disk instead. While a detach or attach runs, that can show either state, so
    # only the operation on the instance tells that it is still running.
    def _is_disk_mounted(self, host_info, volume_id, args):
        # A disk being detached still shows on the instance, but is about to leave it.
        return (_is_same_disk(self._get_instance(args).get("root_volume"), volume_id)
                and not self._is_disk_unmounting(host_info, volume_id, args))

    def _is_disk_mounting(self, host_info, volume_id, args):
        return self._is_operation_running(args, "attachDisk")

    def _is_disk_unmounted(self, host_info, volume_id, args):
        return self._get_instance(args).get("root_volume_device_name") != volume_id

    def _is_disk_unmounting(self, host_info, volume_id, args):
        return self._is_operation_running(args, "detachDisk")

    def _is_root_attached(self, host_info, current_root_volume, args):
        return not self._is_disk_unmounted(host_info, current_root_volume, args)

    def _detach_failed_replacement(self, args, host_info):
        # GCP takes one boot disk, so the original root can't go back while the replacement is
        # there, or still being attached.
        self._wait_while(self._is_disk_mounting, host_info, args.replacement_disk, args)
        instance = self._check(self._get_instance, args)
        if instance and _is_same_disk(instance.get("root_volume"), args.replacement_disk):
            logging.warning("Detaching {} from {}: the failed attach left it there".format(
                args.replacement_disk, args.search_pattern))
            self.cloud.unmount_disk(host_info, instance["root_volume_device_name"])


def _is_same_disk(url, other_url):
    """Disk URLs come both full and as a path from "projects/"."""
    if not url or "projects/" not in url or "projects/" not in other_url:
        return bool(url) and url == other_url
    return url[url.index("projects/"):] == other_url[other_url.index("projects/"):]


class GcpCreateInstancesMethod(CreateInstancesMethod):
    """Subclass for creating instances in GCP. This is responsible for taking in the GCP specific
    flags, such as instance types, subnets, etc.
    """
    SSH_USER = "centos"

    def __init__(self, base_command):
        super(GcpCreateInstancesMethod, self).__init__(base_command)

    def add_extra_args(self):
        super(GcpCreateInstancesMethod, self).add_extra_args()
        self.parser.add_argument("--volume_type", choices=[GCP_SCRATCH, GCP_PERSISTENT,
                                                           GCP_HYPERDISK_BALANCED,
                                                           GCP_HYPERDISK_EXTREME],
                                 default="scratch", help="Storage type for GCP instances.")
        self.parser.add_argument("--instance_template",
                                 help="Instance type template for GCP instances")
        self.parser.add_argument("--read_instance_template", action="store_true",
                                 help="Read the instance template and carry its settings over to "
                                      "this instance: CMEK keys to its disks and enable-oslogin "
                                      "to its metadata. With OS Login on, import the SSH key "
                                      "into the OS Login profile and require the SSH user to be "
                                      "its POSIX username.")
        self.parser.add_argument("--disk_iops", type=int, default=None,
                                 help="Desired iops for instance volumes.")
        self.parser.add_argument("--disk_throughput", type=int, default=None,
                                 help="Desired throughput for instance volumes.")
        self.parser.add_argument("--capacity_reservation", default=None,
                                 help="Capacity reservation to use.")

    def run_create_instance(self, args):
        if args.ssh_user is not None:
            self.SSH_USER = args.ssh_user
        server_type = args.type

        can_ip_forward = (
            server_type.startswith('openvpn-server') or
            server_type.startswith('ipsec-gateway'))

        machine_image = args.machine_image if args.machine_image else \
            self.cloud.get_image(args.region)["selfLink"]

        ssh_keys = None
        if args.private_key_file is not None:
            rsa_key = validated_key_file(args.private_key_file)
            public_key = format_rsa_key(rsa_key, public_key=True)
            ssh_keys = "{}:{} {}".format(self.SSH_USER, public_key, self.SSH_USER)
            self._prepare_os_login(args, public_key)

        self.cloud.create_instance(args, server_type, can_ip_forward, machine_image, ssh_keys)

    def _prepare_os_login(self, args, public_key):
        """Makes the node reachable over SSH when the instance template or the project turns on
        OS Login.

        OS Login ignores the ssh-keys metadata and only accepts keys on the principal's OS Login
        profile, logged in as that profile's POSIX username. Runs before the VM is created so a
        wrong SSH user fails fast instead of timing out in the wait for SSH.
        """
        admin = self.cloud.get_admin()
        template = get_instance_template_to_read(args)
        if admin.get_template_os_login_metadata(template) is not None:
            # create_instance copies the template's value to the instance, where it overrides the
            # project's, also when it turns OS Login off.
            if not admin.is_os_login_enabled_by_template(template):
                return
            source = "Instance template {}".format(template)
        elif admin.is_os_login_enabled_by_project():
            source = "Project {}".format(admin.project)
        else:
            return
        posix_user = admin.import_os_login_ssh_key(public_key)
        if posix_user and posix_user != self.SSH_USER:
            raise YBOpsRuntimeError(
                "{} enables OS Login, which only accepts SSH as the OS Login "
                "POSIX user {}, but the SSH user is {}. Set the SSH user of the universe's Linux "
                "version to {}, or the provider SSH user if the Linux version does not set one."
                .format(source, posix_user, self.SSH_USER, posix_user))


class GcpProvisionInstancesMethod(ProvisionInstancesMethod):
    """Subclass for provisioning instances in GCP. Sets up the proper Create method to point to the
    GCP specific one.
    """

    def __init__(self, base_command):
        super(GcpProvisionInstancesMethod, self).__init__(base_command)

    def add_extra_args(self):
        super(GcpProvisionInstancesMethod, self).add_extra_args()
        self.parser.add_argument("--volume_type", choices=[GCP_SCRATCH, GCP_PERSISTENT,
                                                           GCP_HYPERDISK_BALANCED,
                                                           GCP_HYPERDISK_EXTREME],
                                 default="scratch", help="Storage type for GCP instances.")

    def update_extra_vars_with_args(self, args):
        super(GcpProvisionInstancesMethod, self).update_extra_vars_with_args(args)
        self.extra_vars["device_names"] = self.cloud.get_device_names(args)
        self.extra_vars["mount_points"] = self.cloud.get_mount_points_csv(args)


class GcpCreateRootVolumesMethod(CreateRootVolumesMethod):
    """Subclass for creating root volumes in GCP.
    """
    def __init__(self, base_command):
        super(GcpCreateRootVolumesMethod, self).__init__(base_command)
        self.create_method = GcpCreateInstancesMethod(base_command)

    def create_master_volume(self, args):
        if args.instance_type is None:
            raise YBOpsRuntimeError("instance_type is required for boot disk type selection."
                                    " Please define it using --instance_type argument.")
        name = args.search_pattern[:63] if len(args.search_pattern) > 63 else args.search_pattern
        deviceType = self.cloud.get_admin()._get_boot_disk_type(args.zone, args.instance_type)
        body = {
            "name": name,
            "sizeGb": args.boot_disk_size_gb,
            "type": deviceType,
            "sourceImage": args.machine_image}
        boot_disk_kms_key, _ = self.cloud.get_admin().get_template_disk_kms_keys(
            get_instance_template_to_read(args))
        if boot_disk_kms_key:
            body["diskEncryptionKey"] = {"kmsKeyName": boot_disk_kms_key}
        res = self.cloud.get_admin().create_disk(args.zone, args.instance_tags, body)
        return res["targetLink"]

    # Not invoked. Just keeping it for consistency.
    def delete_instance(self, args):
        name = args.search_pattern[:63] if len(args.search_pattern) > 63 else args.search_pattern
        self.cloud.get_admin().delete_instance(
            args.region, args.zone, name, has_static_ip=args.assign_static_public_ip)


class GcpDeleteRootVolumesMethod(DeleteRootVolumesMethod):
    """Subclass for deleting root volumes in GCP.
    """
    def __init__(self, base_command):
        super(GcpDeleteRootVolumesMethod, self).__init__(base_command)

    def delete_volumes(self, args):
        self.cloud.delete_volumes(args)


class GcpDestroyInstancesMethod(DestroyInstancesMethod):
    """Subclass for deleting instances in GCP. Uses the API to delete instance.
    """

    def __init__(self, base_command):
        super(GcpDestroyInstancesMethod, self).__init__(base_command)

    def callback(self, args):
        filters = "((status = \"RUNNING\") OR (status = \"TERMINATED\"))"
        self.cloud.delete_instance(args, filters=filters)


class GcpQueryRegionsMethod(AbstractMethod):
    def __init__(self, base_command):
        super(GcpQueryRegionsMethod, self).__init__(base_command, "regions")

    def callback(self, args):
        print(json.dumps(self.cloud.get_regions(args)))


class GcpQueryVpcMethod(AbstractMethod):
    def __init__(self, base_command):
        super(GcpQueryVpcMethod, self).__init__(base_command, "vpc")

    def add_extra_args(self):
        super(GcpQueryVpcMethod, self).add_extra_args()
        self.parser.add_argument("--custom_payload", required=False,
                                 help="JSON payload of per-region data.")

    def callback(self, args):
        print(json.dumps(self.cloud.query_vpc(args)))


class GcpQueryZonesMethod(AbstractMethod):
    def __init__(self, base_command):
        super(GcpQueryZonesMethod, self).__init__(base_command, "zones")

    def add_extra_args(self):
        super(GcpQueryZonesMethod, self).add_extra_args()
        self.parser.add_argument(
            "--dest_vpc_id", default=None,
            help="Custom VPC to get zone and subnet info for.")
        self.parser.add_argument("--custom_payload", required=False,
                                 help="JSON payload of per-region data.")

    def callback(self, args):
        print(json.dumps(self.cloud.get_zones(args)))


class GcpQueryInstanceTypesMethod(AbstractMethod):
    def __init__(self, base_command):
        super(GcpQueryInstanceTypesMethod, self).__init__(base_command, "instance_types")

    def add_extra_args(self):
        super(GcpQueryInstanceTypesMethod, self).add_extra_args()
        self.parser.add_argument("--regions", nargs='+')
        self.parser.add_argument("--custom_payload", required=False,
                                 help="JSON payload of per-region data.")

    def callback(self, args):
        print(json.dumps(self.cloud.get_instance_types(args)))


class GcpQueryCurrentHostMethod(AbstractMethod):
    def __init__(self, base_command):
        super(GcpQueryCurrentHostMethod, self).__init__(base_command, "current-host")
        # We do not need cloud credentials to query metadata.
        self.need_validation = False

    def callback(self, args):
        print(json.dumps(self.cloud.get_current_host_info()))


class GcpQueryOsLoginUserMethod(AbstractMethod):
    def __init__(self, base_command):
        super(GcpQueryOsLoginUserMethod, self).__init__(base_command, "os-login-user")

    def callback(self, args):
        print(json.dumps(
            {"username": self.cloud.get_admin().get_os_login_posix_username()}))


class GcpQueryPreemptibleInstanceMethod(AbstractMethod):
    def __init__(self, base_command):
        super(GcpQueryPreemptibleInstanceMethod, self).__init__(base_command, "spot-pricing")

    def add_extra_args(self):
        super(GcpQueryPreemptibleInstanceMethod, self).add_extra_args()
        self.parser.add_argument("--instance_type", required=True,
                                 help="The instance type to get pricing info for")

    def callback(self, args):
        try:
            if args.region is None:
                raise YBOpsRuntimeError("Must specify a region to query spot price")
            print(json.dumps({'SpotPrice': self.cloud.get_spot_pricing(args)}))
        except YBOpsRuntimeError as ye:
            print(json.dumps({"error": get_exception_message(ye)}))


class GcpAccessAddKeyMethod(AbstractAccessMethod):
    def __init__(self, base_command):
        super(GcpAccessAddKeyMethod, self).__init__(base_command, "add-key")

    def callback(self, args):
        (private_key_file, public_key_file) = self.validate_key_files(args)
        print(json.dumps({"private_key": private_key_file, "public_key": public_key_file}))


class GcpAbstractNetworkMethod(AbstractMethod):
    def __init__(self, base_command, method_name):
        super(GcpAbstractNetworkMethod, self).__init__(base_command, method_name)

    def add_extra_args(self):
        super(GcpAbstractNetworkMethod, self).add_extra_args()
        self.parser.add_argument("--metadata_override", required=False,
                                 help="A custom YML metadata override file.")

    def preprocess_args(self, args):
        super(GcpAbstractNetworkMethod, self).preprocess_args(args)
        if args.metadata_override:
            self.cloud.update_metadata(args.metadata_override)


class GcpNetworkBootstrapMethod(GcpAbstractNetworkMethod):
    def __init__(self, base_command):
        super(GcpNetworkBootstrapMethod, self).__init__(base_command, "bootstrap")

    def add_extra_args(self):
        """Setup the CLI options network bootstrap."""
        super(GcpNetworkBootstrapMethod, self).add_extra_args()
        self.parser.add_argument("--custom_payload", required=False,
                                 help="JSON payload of per-region data.")

    def callback(self, args):
        try:
            print(json.dumps(self.cloud.network_bootstrap(args)))
        except YBOpsRuntimeError as ye:
            print(json.dumps({"error": get_exception_message(ye)}))


class GcpNetworkCleanupMethod(GcpAbstractNetworkMethod):
    def __init__(self, base_command):
        super(GcpNetworkCleanupMethod, self).__init__(base_command, "cleanup")

    def add_extra_args(self):
        """Setup the CLI options network cleanup."""
        super(GcpNetworkCleanupMethod, self).add_extra_args()
        self.parser.add_argument("--custom_payload", required=False,
                                 help="JSON payload of per-region data.")

    def callback(self, args):
        try:
            print(json.dumps(self.cloud.network_cleanup(args)))
        except YBOpsRuntimeError as ye:
            print(json.dumps({"error": get_exception_message(ye)}))


class GcpNetworkQueryMethod(GcpAbstractNetworkMethod):
    def __init__(self, base_command):
        super(GcpNetworkQueryMethod, self).__init__(base_command, "query")

    def add_extra_args(self):
        """Setup the CLI options network queries."""
        super(GcpNetworkQueryMethod, self).add_extra_args()
        self.parser.add_argument("--custom_payload", required=False,
                                 help="JSON payload of per-region data.")

    def callback(self, args):
        try:
            print(json.dumps(self.cloud.query_vpc(args)))
        except YBOpsRuntimeError as ye:
            print(json.dumps({"error": get_exception_message(ye)}))


class GcpChangeInstanceTypeMethod(ChangeInstanceTypeMethod):
    def __init__(self, base_command):
        super(GcpChangeInstanceTypeMethod, self).__init__(base_command)

    def add_extra_args(self):
        super(GcpChangeInstanceTypeMethod, self).add_extra_args()
        self.parser.add_argument("--capacity_reservation", default=None,
                                 help="Capacity reservation group to use.")

    def _change_instance_type(self, args, host_info):
        self.cloud.change_instance_type(host_info, args.instance_type, args.capacity_reservation)

    def _host_info(self, args, host_info):
        args.private_ip = host_info["private_ip"]
        result = vars(args).copy()
        result['instance_type'] = host_info["instance_type"]
        return result


class GcpResumeInstancesMethod(AbstractInstancesMethod):
    def __init__(self, base_command):
        super(GcpResumeInstancesMethod, self).__init__(base_command,  "resume")

    def add_extra_args(self):
        super(GcpResumeInstancesMethod, self).add_extra_args()
        self.parser.add_argument("--node_ip", default=None,
                                 help="The ip of the instance to resume.")
        self.parser.add_argument("--capacity_reservation", default=None,
                                 help="Capacity reservation group to use.")

    def callback(self, args):
        self.update_extra_vars_with_args(args)
        if args.boot_script is not None:
            self.cloud.update_user_data(args)
        server_ports = self.get_server_ports_to_check(args)
        self.cloud.start_instance(vars(args), server_ports, args.capacity_reservation)


class GcpPauseInstancesMethod(AbstractInstancesMethod):
    def __init__(self, base_command):
        super(GcpPauseInstancesMethod, self).__init__(base_command, "pause")

    def add_extra_args(self):
        super(GcpPauseInstancesMethod, self).add_extra_args()
        self.parser.add_argument("--node_ip", default=None,
                                 help="The ip of the instance to pause.")

    def callback(self, args):
        self.cloud.stop_instance(vars(args))


class GcpHardRebootInstancesMethod(HardRebootInstancesMethod):
    def __init__(self, base_command):
        super(GcpHardRebootInstancesMethod, self).__init__(base_command)
        self.valid_states = ('RUNNING', 'STOPPING', 'TERMINATED', 'PROVISIONING', 'STAGING')
        self.valid_stoppable_states = ('RUNNING', 'STOPPING')


class GcpUpdateMountedDisksMethod(UpdateMountedDisksMethod):
    def __init__(self, base_command):
        super(GcpUpdateMountedDisksMethod, self).__init__(base_command)

    def add_extra_args(self):
        super(GcpUpdateMountedDisksMethod, self).add_extra_args()
        self.parser.add_argument("--volume_type", choices=[GCP_SCRATCH, GCP_PERSISTENT,
                                                           GCP_HYPERDISK_BALANCED,
                                                           GCP_HYPERDISK_EXTREME],
                                 default="scratch", help="Storage type for GCP instances.")


class GcpTagsMethod(AbstractInstancesMethod):
    def __init__(self, base_command):
        super(GcpTagsMethod, self).__init__(base_command, "tags")

    def add_extra_args(self):
        super(GcpTagsMethod, self).add_extra_args()
        self.parser.add_argument("--remove_tags", required=False,
                                 help="Tag keys to remove.")

    def callback(self, args):
        self.cloud.modify_tags(args)


class GcpUpdateMetadataSshKeysMethod(AbstractInstancesMethod):
    """Makes the instance's ssh-keys metadata follow an access key rotation."""

    def __init__(self, base_command):
        super(GcpUpdateMetadataSshKeysMethod, self).__init__(
            base_command, "update_metadata_ssh_keys")

    def add_extra_args(self):
        super(GcpUpdateMetadataSshKeysMethod, self).add_extra_args()
        self.parser.add_argument("--add_public_key", default=None,
                                 help="Public key to add, for each user that has "
                                      "--old_public_key, or for --ssh_user if none does.")
        self.parser.add_argument("--old_public_key", default=None,
                                 help="Public key being rotated out.")
        self.parser.add_argument("--remove_public_key", default=None,
                                 help="Public key to remove for every user.")

    def callback(self, args):
        if bool(args.add_public_key) == bool(args.remove_public_key):
            raise YBOpsRuntimeError(
                "Exactly one of --add_public_key and --remove_public_key is required")
        if args.add_public_key and not args.ssh_user:
            raise YBOpsRuntimeError("--ssh_user is required with --add_public_key")
        admin = self.cloud.get_admin()
        if args.add_public_key:
            admin.add_metadata_ssh_key(args.zone, args.search_pattern, args.add_public_key,
                                       args.ssh_user, args.old_public_key)
        else:
            admin.remove_metadata_ssh_key(args.zone, args.search_pattern,
                                          args.remove_public_key)


class GcpQueryDeviceNames(AbstractMethod):
    def __init__(self, base_command):
        super(GcpQueryDeviceNames, self).__init__(base_command, "device_names")

    def add_extra_args(self):
        super(GcpQueryDeviceNames, self).add_extra_args()
        self.parser.add_argument("--volume_type", choices=[GCP_SCRATCH, GCP_PERSISTENT,
                                                           GCP_HYPERDISK_BALANCED,
                                                           GCP_HYPERDISK_EXTREME],
                                 default="scratch", help="Storage type for GCP instances.")
        self.parser.add_argument("--instance_type",
                                 required=False,
                                 help="The instance type to act on")
        self.parser.add_argument("--num_volumes", type=int, default=0,
                                 help="number of volumes to mount at the default path (/mnt/d#)")

    def callback(self, args):
        print(json.dumps(self.cloud.get_device_names(args)))


class GcpUpdateDiskMethod(UpdateDiskMethod):
    def __init__(self, base_command):
        super(GcpUpdateDiskMethod, self).__init__(base_command)

    def add_extra_args(self):
        super(GcpUpdateDiskMethod, self).add_extra_args()
        self.parser.add_argument("--disk_iops", type=int, default=None,
                                 help="Disk IOPS to provision.")
        self.parser.add_argument("--disk_throughput", type=int, default=None,
                                 help="Disk throughput to provision.")
