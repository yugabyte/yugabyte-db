# Copyright 2026 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

import base64
import hashlib
import json
import logging
import os
import random
import re
import time
import requests

from ybops.common.exceptions import YBOpsRuntimeError, YBOpsRecoverableError
from ybops.cloud.common.utils import request_retry_decorator
from ybops.cloud.oci.errors import format_oci_error
from ybops.utils import DNS_RECORD_SET_TTL, MIN_MEM_SIZE_GB, MIN_NUM_CORES
from ybops.utils.ssh import format_rsa_key, validated_key_file
from threading import Thread

import oci
from oci.core import (
    ComputeClient,
    VirtualNetworkClient,
    BlockstorageClient,
    ComputeManagementClient,
)
from oci.dns import DnsClient
from oci.identity import IdentityClient
from oci.core.models import (
    CaptureConsoleHistoryDetails,
    LaunchInstanceDetails,
    CreateVnicDetails,
    LaunchInstanceShapeConfigDetails,
    InstanceSourceViaImageDetails,
    CreateVolumeDetails,
    AttachVolumeDetails,
    AttachParavirtualizedVolumeDetails,
    CreateSubnetDetails,
    CreateVcnDetails,
    CreateSecurityListDetails,
    IngressSecurityRule,
    EgressSecurityRule,
    TcpOptions,
    PortRange,
    UpdateBootVolumeDetails,
    UpdateInstanceDetails,
    UpdateInstanceShapeConfigDetails,
    UpdateInstanceSourceViaImageDetails
)
from oci.dns.models import RecordDetails, UpdateDomainRecordsDetails
from oci.work_requests import WorkRequestClient

# Sticky launch fields copied from an Instance Configuration when seeding a
# plain LaunchInstance. YBA-owned fields (shape, image, subnet, metadata, ...)
# are applied separately and always win.
_INSTANCE_CONFIG_ATTRIBUTES = (
    "agent_config",
    "availability_config",
    "platform_config",
    "instance_options",
    "launch_options",
    "launch_mode",
    "is_pv_encryption_in_transit_enabled",
    "defined_tags",
    "extended_metadata",
    "capacity_reservation_id",
    "dedicated_vm_host_id",
    "compute_cluster_id",
    "preemptible_instance_config",
    "preferred_maintenance_action",
    "ipxe_script",
    "security_attributes",
    "licensing_configs",
    "is_ai_enterprise_enabled",
    "placement_constraint_details",
    "cluster_placement_group_id",
)

# IC nested models use InstanceConfiguration*-prefixed classes; LaunchInstanceDetails
# requires the non-prefixed equivalents. Most map by stripping the prefix; a few
# IC type names do not match the launch type name 1:1.
_IC_TYPE_TO_LAUNCH_TYPE = {
    "InstanceConfigurationAvailabilityConfig": "LaunchInstanceAvailabilityConfigDetails",
}

# Sticky fields tied to IC shape/image/availability domain. When YBA overrides
# any of those, dependent fields must not be copied or OCI rejects the launch
# (e.g. AMD_VM platform_config with VM.Standard2.1).
_SHAPE_DEPENDENT_ATTRIBUTES = frozenset((
    "platform_config",
    "launch_options",
    "launch_mode",
    "capacity_reservation_id",
    "dedicated_vm_host_id",
    "compute_cluster_id",
    "preemptible_instance_config",
    "placement_constraint_details",
    "cluster_placement_group_id",
))

_IMAGE_DEPENDENT_ATTRIBUTES = frozenset((
    "launch_options",
    "launch_mode",
    "ipxe_script",
    "licensing_configs",
))

_AVAILABILITY_DOMAIN_DEPENDENT_ATTRIBUTES = frozenset((
    "capacity_reservation_id",
    "dedicated_vm_host_id",
    "compute_cluster_id",
    "placement_constraint_details",
    "cluster_placement_group_id",
))


def is_local_nvme_shape(shape):
    return bool(shape) and ("DenseIO" in shape or "HPC" in shape)


OCI_TENANCY_ID_ENV = "OCI_TENANCY_ID"
OCI_USER_ID_ENV = "OCI_USER_ID"
OCI_FINGERPRINT_ENV = "OCI_FINGERPRINT"
OCI_PRIVATE_KEY_CONTENT_ENV = "OCI_PRIVATE_KEY_CONTENT"
OCI_REGION_ENV = "OCI_REGION"
OCI_COMPARTMENT_ID_ENV = "OCI_COMPARTMENT_ID"
OCI_AUTH_TYPE_ENV = "OCI_AUTH_TYPE"

OCI_VOLUME_TYPE_STANDARD = "standard"
OCI_VOLUME_TYPE_HIGH_PERFORMANCE = "high_performance"
OCI_VOLUME_TYPE_ULTRA_HIGH_PERFORMANCE = "ultra_high_performance"
OCI_VOLUME_TYPE_BALANCED = "oci_balanced"
OCI_VOLUME_TYPE_HIGHER_PERF = "oci_higherperformance"
OCI_VOLUME_TYPE_LOWER_COST = "oci_lowercost"

OCI_INSTANCE_RUNNING = "RUNNING"
OCI_INSTANCE_STOPPED = "STOPPED"
OCI_INSTANCE_STOPPING = "STOPPING"
OCI_INSTANCE_STARTING = "STARTING"
OCI_INSTANCE_PROVISIONING = "PROVISIONING"
OCI_INSTANCE_TERMINATED = "TERMINATED"
OCI_INSTANCE_TERMINATING = "TERMINATING"

YUGABYTE_VCN_PREFIX = "yugabyte-vcn-{}"
YUGABYTE_SUBNET_PREFIX = "yugabyte-subnet-{}"
YUGABYTE_SG_PREFIX = "yugabyte-sl-{}"

DEFAULT_BOOT_VOLUME_SIZE_GB = 50
MIN_BOOT_VOLUME_SIZE_GB = 50
BOOT_VOLUME_REPLACEMENT_TIMEOUT_SECONDS = 600
BOOT_VOLUME_HYDRATION_TIMEOUT_SECONDS = 1800
OCI_WORK_REQUEST_TERMINAL_STATES = ("SUCCEEDED", "FAILED", "CANCELED")
# Instance tags replace_boot_volume copies to the boot volume it keeps.
NODE_TAG_KEYS = ("universe-uuid", "node-uuid")
# VPUs/GB OCI gives a boot volume when none is set, as on a replacement.
OCI_DEFAULT_BOOT_VOLUME_VPUS_PER_GB = 10

# Nodes started together join their reservation one at a time, about 95 seconds apart, so the last
# one waits for the rest. Kept below yb.devops.command_timeout.
CAPACITY_RESERVATION_JOIN_TIMEOUT_SECONDS = 2 * 60 * 60

AARCH64_ARCHITECTURES = ("aarch64", "arm64")

# Max length of a single DNS label per RFC 1035.
MAX_DNS_LABEL_LENGTH = 63
DNS_LABEL_HASH_LENGTH = 8


def oci_instance_action_conflict_handler(e):
    """OCI returns 409 when instance_action is called during background modification."""
    return isinstance(e, oci.exceptions.ServiceError) and e.status == 409


def oci_instance_action_conflict_retry(fn):
    return request_retry_decorator(fn, oci_instance_action_conflict_handler)


def sanitize_dns_label(name):
    """Convert an arbitrary instance name into a valid OCI VNIC hostname label.

    OCI hostname labels back the VCN-internal DNS records and must comply with
    RFC 952/1123: only alphanumeric characters and hyphens, must start with a
    letter, must not end with a hyphen, and be at most 63 characters long.
    Returns None if no valid label can be derived from the given name.

    Hostname labels must be unique within a subnet, and the part of a node name
    that tells nodes apart (-n1, -n2, ...) is at its end, so a longer label is
    not just cut: it keeps its start and ends with a hash of the whole label.
    """
    if not name:
        return None
    label = re.sub(r"[^a-zA-Z0-9-]", "-", name).lower()
    # Collapse runs of hyphens and trim leading/trailing ones.
    label = re.sub(r"-+", "-", label).strip("-")
    if not label:
        return None
    # Labels must begin with a letter.
    if not label[0].isalpha():
        label = "h" + label
    if len(label) <= MAX_DNS_LABEL_LENGTH:
        return label
    digest = hashlib.sha256(label.encode("utf-8")).hexdigest()[:DNS_LABEL_HASH_LENGTH]
    head = label[:MAX_DNS_LABEL_LENGTH - DNS_LABEL_HASH_LENGTH - 1].rstrip("-")
    return "{}-{}".format(head, digest)


def uses_instance_principal():
    return os.environ.get(OCI_AUTH_TYPE_ENV, "").upper() == "INSTANCE_PRINCIPAL"


def get_oci_config():
    region = os.environ.get(OCI_REGION_ENV)

    if uses_instance_principal():
        if not region:
            raise YBOpsRuntimeError(
                "OCI_REGION is required when using instance principal authentication.")
        return {"region": region}

    tenancy_id = os.environ.get(OCI_TENANCY_ID_ENV)
    user_id = os.environ.get(OCI_USER_ID_ENV)
    fingerprint = os.environ.get(OCI_FINGERPRINT_ENV)
    private_key_content = os.environ.get(OCI_PRIVATE_KEY_CONTENT_ENV)

    if tenancy_id and user_id and fingerprint and private_key_content and region:
        config = {
            "user": user_id,
            "fingerprint": fingerprint,
            "tenancy": tenancy_id,
            "region": region,
            "key_content": private_key_content
        }

        try:
            oci.config.validate_config(config)
        except Exception as e:
            raise YBOpsRuntimeError(
                "Invalid OCI configuration: {}".format(str(e)))

        return config

    raise YBOpsRuntimeError(
        "OCI configuration not found. Set environment variables "
        "(OCI_TENANCY_ID, OCI_USER_ID, OCI_FINGERPRINT, "
        "OCI_PRIVATE_KEY_CONTENT, "
        "OCI_REGION, OCI_COMPARTMENT_ID) or set OCI_AUTH_TYPE=INSTANCE_PRINCIPAL "
        "when running on an OCI instance with instance principal.")


def get_compartment_id():
    compartment_id = os.environ.get(OCI_COMPARTMENT_ID_ENV)
    if compartment_id:
        return compartment_id
    config = get_oci_config()
    return config.get("tenancy")


class OciCloudAdmin:

    def __init__(self, metadata=None):
        self.metadata = metadata or {}
        self._config = None
        self._compute_client = None
        self._compute_management_client = None
        self._network_client = None
        self._blockstorage_client = None
        self._identity_client = None
        self._dns_client = None
        self._compartment_id = None

    @property
    def config(self):
        if self._config is None:
            self._config = get_oci_config()
        return self._config

    def _build_client(self, client_class):
        if uses_instance_principal():
            signer = oci.auth.signers.InstancePrincipalsSecurityTokenSigner()
            return client_class(self.config, signer=signer)
        return client_class(self.config)

    def _list_all(self, list_func, *args, **kwargs):
        return oci.pagination.list_call_get_all_results(list_func, *args, **kwargs).data

    @property
    def compartment_id(self):
        if self._compartment_id is None:
            self._compartment_id = get_compartment_id()
        return self._compartment_id

    @property
    def compute_client(self):
        if self._compute_client is None:
            self._compute_client = self._build_client(ComputeClient)
        return self._compute_client

    @property
    def compute_management_client(self):
        if self._compute_management_client is None:
            self._compute_management_client = self._build_client(ComputeManagementClient)
        return self._compute_management_client

    @property
    def network_client(self):
        if self._network_client is None:
            self._network_client = self._build_client(VirtualNetworkClient)
        return self._network_client

    @property
    def blockstorage_client(self):
        if self._blockstorage_client is None:
            self._blockstorage_client = self._build_client(BlockstorageClient)
        return self._blockstorage_client

    @property
    def dns_client(self):
        if self._dns_client is None:
            self._dns_client = self._build_client(DnsClient)
        return self._dns_client

    @property
    def identity_client(self):
        if self._identity_client is None:
            self._identity_client = self._build_client(IdentityClient)
        return self._identity_client

    def set_region(self, region):
        self.config["region"] = region
        self._compute_client = None
        self._compute_management_client = None
        self._network_client = None
        self._blockstorage_client = None
        self._identity_client = None

    def get_regions(self):
        regions = self.identity_client.list_regions()
        return [r.name for r in regions.data]

    def get_availability_domains(self, compartment_id=None):
        comp_id = compartment_id or self.compartment_id
        ads = self.identity_client.list_availability_domains(comp_id)
        return [ad.name for ad in ads.data]

    def resolve_availability_domain(self, ad_name, compartment_id=None):
        comp_id = compartment_id or self.compartment_id
        ads = self.identity_client.list_availability_domains(comp_id).data
        if ad_name.startswith('ocid1.'):
            return ad_name
        target = ad_name.lower()
        # Already in the "<prefix>:<REGION>-AD-N" shape; normalize against the API list.
        if ':' in ad_name:
            for ad in ads:
                if ad.name.lower() == target:
                    return ad.name
            # Fall through; let it raise below.
        # Match "Availability Domain N" or "...-AD-N" by AD number, case-insensitive.
        suffix = None
        if target.startswith("availability domain "):
            suffix = "-ad-" + target.split()[-1]
        elif "-ad-" in target:
            suffix = "-ad-" + target.rsplit("-ad-", 1)[1]
        if suffix:
            for ad in ads:
                if ad.name.lower().endswith(suffix):
                    return ad.name
        # Last resort: exact case-insensitive match against the full API name.
        for ad in ads:
            if ad.name.lower() == target:
                return ad.name
        raise YBOpsRuntimeError(
            "Could not resolve OCI availability domain '{}' in compartment {}. "
            "Available: {}".format(ad_name, comp_id, [ad.name for ad in ads]))

    def get_fault_domains(self, availability_domain, compartment_id=None):
        comp_id = compartment_id or self.compartment_id
        fds = self.identity_client.list_fault_domains(comp_id, availability_domain)
        return [fd.name for fd in fds.data]

    def get_shapes(self, compartment_id=None, availability_domain=None):
        comp_id = compartment_id or self.compartment_id
        return self._list_all(
            self.compute_client.list_shapes, comp_id, availability_domain=availability_domain)

    def get_instance_types(self, region=None):
        if region:
            self.set_region(region)

        shapes = self.get_shapes()
        result = {}
        for shape in shapes:
            # Flex DenseIO/HPC ListShapes fields are family defaults (1 OCPU / 16 GB), not a
            # launchable SKU. YAML owns those types.
            if is_local_nvme_shape(shape.shape) and "Flex" in shape.shape:
                continue
            ocpus = getattr(shape, 'ocpus', None) or getattr(shape, 'ocpu_count', 0)
            memory_gb = getattr(shape, 'memory_in_gbs', 0)

            if ocpus and memory_gb:
                local_disks = getattr(shape, "local_disks", 0) or 0
                local_disks_in_gbs = getattr(shape, "local_disks_in_gbs", 0) or 0
                result[shape.shape] = {
                    "numCores": float(ocpus),
                    "memSizeGb": float(memory_gb),
                    "description": shape.shape,
                    "isShared": "Flex" in shape.shape or "Micro" in shape.shape,
                    "localDisks": int(local_disks),
                    "localDisksInGbs": float(local_disks_in_gbs)
                }
        return result

    def get_images(self, compartment_id=None, operating_system=None, shape=None):
        comp_id = compartment_id or self.compartment_id
        return self._list_all(
            self.compute_client.list_images,
            comp_id,
            operating_system=operating_system,
            shape=shape)

    def get_app_catalog_image(self, region, listing_id, resource_version=None):
        """Resolve a region-independent PIC listing to the region-specific image OCID."""
        self.set_region(region)
        if resource_version:
            # A pinned version can be fetched directly, no need to list all versions.
            try:
                version = self.compute_client.get_app_catalog_listing_resource_version(
                    listing_id, resource_version).data
            except oci.exceptions.ServiceError as e:
                if e.status == 404:
                    return None
                raise
            return version.listing_resource_id
        # No pinned version: list versions and pick the most recently published.
        versions = self.compute_client.list_app_catalog_listing_resource_versions(
            listing_id).data
        if not versions:
            return None
        match = max(versions, key=lambda v: v.time_published)
        return match.listing_resource_id

    def get_image(self, image_id):
        return self.compute_client.get_image(image_id).data

    def get_vcns(self, compartment_id=None):
        comp_id = compartment_id or self.compartment_id
        vcns = self.network_client.list_vcns(comp_id)
        return vcns.data

    def get_vcn(self, vcn_id):
        return self.network_client.get_vcn(vcn_id).data

    def get_subnets(self, compartment_id=None, vcn_id=None):
        comp_id = compartment_id or self.compartment_id
        subnets = self.network_client.list_subnets(comp_id, vcn_id=vcn_id)
        return subnets.data

    def get_subnet(self, subnet_id):
        return self.network_client.get_subnet(subnet_id).data

    def create_vcn(self, region, cidr_block="10.0.0.0/16", display_name=None):
        self.set_region(region)
        vcn_name = display_name or YUGABYTE_VCN_PREFIX.format(region)
        vcn_details = CreateVcnDetails(
            compartment_id=self.compartment_id,
            cidr_block=cidr_block,
            display_name=vcn_name,
            dns_label=vcn_name.replace("-", "")[:15]
        )
        vcn = self.network_client.create_vcn(vcn_details)
        return self._wait_for_resource_state(
            self.network_client.get_vcn, vcn.data.id, "AVAILABLE")

    def create_subnet(self, vcn_id, cidr_block, availability_domain=None, display_name=None):
        vcn = self.get_vcn(vcn_id)
        ad_or_default = availability_domain or "default"
        subnet_name = display_name or YUGABYTE_SUBNET_PREFIX.format(ad_or_default)

        subnet_details = CreateSubnetDetails(
            compartment_id=self.compartment_id,
            vcn_id=vcn_id,
            cidr_block=cidr_block,
            display_name=subnet_name,
            availability_domain=availability_domain,
            dns_label=subnet_name.replace("-", "")[:15]
        )
        subnet = self.network_client.create_subnet(subnet_details)
        return self._wait_for_resource_state(
            self.network_client.get_subnet, subnet.data.id, "AVAILABLE")

    def delete_vcn(self, vcn_id):
        self.network_client.delete_vcn(vcn_id)

    def delete_subnet(self, subnet_id):
        self.network_client.delete_subnet(subnet_id)

    def get_instance_configuration_launch_details(self, instance_configuration_id):
        """Fetch launch_details from an Instance Configuration to seed a plain launch."""
        try:
            ic = self.compute_management_client.get_instance_configuration(
                instance_configuration_id).data
        except Exception as e:
            raise YBOpsRuntimeError(
                "Failed to fetch OCI Instance Configuration {}: {}".format(
                    instance_configuration_id, format_oci_error(e) or e))
        instance_details = getattr(ic, "instance_details", None)
        launch_details = (
            getattr(instance_details, "launch_details", None) if instance_details else None)
        if launch_details is None:
            raise YBOpsRuntimeError(
                "OCI Instance Configuration {} has no launch details to seed from".format(
                    instance_configuration_id))
        return launch_details

    @staticmethod
    def _merge_freeform_tags(ic_tags, yba_tags):
        """Merge IC + YBA freeform tags; YBA wins and no input tag is removed."""
        merged = dict(ic_tags or {})
        merged.update(yba_tags or {})
        if len(merged) > 10:
            keys = ", ".join(sorted(merged))
            raise YBOpsRuntimeError(
                "OCI supports at most 10 freeform tags per resource, but merging "
                "YBA and Instance Configuration tags would apply {} tags ({}). "
                "Remove at least {} tag(s) from YBA or the Instance Configuration."
                .format(len(merged), keys, len(merged) - 10))
        return merged

    @staticmethod
    def _ic_model_to_launch_model(value):
        """Convert InstanceConfiguration* SDK models to LaunchInstance* equivalents.

        get_instance_configuration returns nested objects typed for the IC API
        (e.g. InstanceConfigurationInstanceOptions). LaunchInstanceDetails rejects
        those during request serialization and requires InstanceOptions, etc.
        """
        if value is None or isinstance(value, (str, int, float, bool, dict)):
            return value
        if isinstance(value, list):
            return [OciCloudAdmin._ic_model_to_launch_model(v) for v in value]

        type_name = type(value).__name__
        if not type_name.startswith("InstanceConfiguration"):
            return value

        target_name = _IC_TYPE_TO_LAUNCH_TYPE.get(
            type_name, type_name[len("InstanceConfiguration"):])
        target_cls = getattr(oci.core.models, target_name, None)
        if target_cls is None:
            logging.warning(
                "[app] Skipping Instance Configuration sticky field type %s; "
                "no LaunchInstance equivalent %s", type_name, target_name)
            return None

        data = oci.util.to_dict(value)
        kwargs = {k: v for k, v in data.items() if v is not None}
        # Agent plugins come back as dicts from to_dict; rehydrate to the launch model.
        if target_name == "LaunchInstanceAgentConfigDetails" and kwargs.get("plugins_config"):
            plugin_cls = getattr(oci.core.models, "InstanceAgentPluginConfigDetails", None)
            if plugin_cls is not None:
                plugins = []
                for plugin in kwargs["plugins_config"]:
                    if isinstance(plugin, dict):
                        plugins.append(plugin_cls(
                            **{pk: pv for pk, pv in plugin.items() if pv is not None}))
                    else:
                        plugins.append(plugin)
                kwargs["plugins_config"] = plugins
        try:
            return target_cls(**kwargs)
        except Exception as e:
            logging.warning(
                "[app] Failed to convert %s -> %s (%s); omitting sticky field",
                type_name, target_name, e)
            return None

    def _build_launch_details_from_instance_configuration(
            self, ic_launch_details, availability_domain, subnet_id, instance_name,
            shape, shape_config, image_id, boot_volume_size_gb, assign_public_ip,
            hostname_label, metadata, freeform_tags, fault_domain=None):
        """Seed LaunchInstanceDetails from an IC, then apply YBA-required overrides.

        OCI rejects changing shape/subnet/image via launch_instance_configuration when
        those values are already stored on the IC. Fetching the IC and launching with
        plain launch_instance avoids that lock while preserving sticky IC settings
        (platform_config, agent_config, IMDS options, etc.).
        """
        ic_shape = getattr(ic_launch_details, "shape", None)
        ic_source_details = getattr(ic_launch_details, "source_details", None)
        ic_image_id = (
            getattr(ic_source_details, "image_id", None) if ic_source_details else None)
        ic_availability_domain = getattr(
            ic_launch_details, "availability_domain", None)

        shape_unchanged = (
            ic_shape is not None and shape is not None and
            ic_shape.lower() == shape.lower()
        )
        image_unchanged = (
            ic_image_id is not None and image_id is not None and
            ic_image_id == image_id
        )
        availability_domain_unchanged = (
            ic_availability_domain is not None and availability_domain is not None and
            ic_availability_domain == availability_domain
        )

        sticky = {}
        for attr in _INSTANCE_CONFIG_ATTRIBUTES:
            value = getattr(ic_launch_details, attr, None)
            if value is None:
                continue
            mismatched_dependencies = []
            if not shape_unchanged and attr in _SHAPE_DEPENDENT_ATTRIBUTES:
                mismatched_dependencies.append(
                    "shape '{}' differs from IC shape '{}'".format(shape, ic_shape))
            if not image_unchanged and attr in _IMAGE_DEPENDENT_ATTRIBUTES:
                mismatched_dependencies.append(
                    "image '{}' differs from IC image '{}'".format(
                        image_id, ic_image_id))
            if (
                    not availability_domain_unchanged and
                    attr in _AVAILABILITY_DOMAIN_DEPENDENT_ATTRIBUTES):
                mismatched_dependencies.append(
                    "availability domain '{}' differs from IC availability domain '{}'"
                    .format(availability_domain, ic_availability_domain))
            if mismatched_dependencies:
                logging.info(
                    "[app] Omitting Instance Configuration sticky field '%s' because %s",
                    attr, "; ".join(mismatched_dependencies))
                continue
            converted = self._ic_model_to_launch_model(value)
            if converted is not None:
                sticky[attr] = converted

        merged_metadata = dict(getattr(ic_launch_details, "metadata", None) or {})
        merged_metadata.update(metadata or {})

        merged_tags = self._merge_freeform_tags(
            getattr(ic_launch_details, "freeform_tags", None), freeform_tags)

        # Prefer YBA fault domain when set; otherwise keep the IC value.
        resolved_fault_domain = fault_domain
        if resolved_fault_domain is None:
            resolved_fault_domain = getattr(ic_launch_details, "fault_domain", None)

        return LaunchInstanceDetails(
            compartment_id=self.compartment_id,
            availability_domain=availability_domain,
            fault_domain=resolved_fault_domain,
            shape=shape,
            shape_config=shape_config,
            display_name=instance_name,
            source_details=InstanceSourceViaImageDetails(
                image_id=image_id,
                boot_volume_size_in_gbs=boot_volume_size_gb
            ),
            create_vnic_details=CreateVnicDetails(
                subnet_id=subnet_id,
                assign_public_ip=assign_public_ip,
                display_name="{}-vnic".format(instance_name),
                hostname_label=hostname_label
            ),
            metadata=merged_metadata,
            freeform_tags=merged_tags,
            **sticky
        )

    def create_instance(self, region, availability_domain, subnet_id, instance_name,
                        shape, server_type, image_id, num_volumes, volume_size,
                        boot_volume_size_gb=None, assign_public_ip=True,
                        ssh_public_key=None, user_data=None, tags=None,
                        fault_domain=None, volume_type=OCI_VOLUME_TYPE_STANDARD,
                        ocpus=None, memory_in_gbs=None, node_uuid=None,
                        instance_template=None, capacity_reservation_id=None, **kwargs):
        self.set_region(region)

        availability_domain = self.resolve_availability_domain(availability_domain)

        metadata = {}
        if ssh_public_key:
            metadata["ssh_authorized_keys"] = ssh_public_key
        if user_data:
            metadata["user_data"] = base64.b64encode(user_data.encode()).decode()

        shape_config = None
        if "Flex" in shape:
            if is_local_nvme_shape(shape):
                if not ocpus or not memory_in_gbs:
                    raise YBOpsRuntimeError(
                        "DenseIO/HPC Flex shape {} requires --ocpus and --memory_in_gbs".format(
                            shape))
                shape_config = LaunchInstanceShapeConfigDetails(
                    ocpus=float(ocpus),
                    memory_in_gbs=float(memory_in_gbs),
                    nvmes=int(num_volumes) if num_volumes else 1
                )
            else:
                shape_config = LaunchInstanceShapeConfigDetails(
                    ocpus=float(ocpus) if ocpus else 2.0,
                    memory_in_gbs=float(memory_in_gbs) if memory_in_gbs else 16.0
                )

        actual_boot_size = max(boot_volume_size_gb or DEFAULT_BOOT_VOLUME_SIZE_GB,
                               MIN_BOOT_VOLUME_SIZE_GB)

        # Assign a VCN-internal DNS hostname when the target subnet has DNS
        # enabled (i.e. has a dns_label). This makes OCI publish an A record so
        # the node is reachable via its FQDN in addition to its private IP.
        # Subnets without a dns_label reject hostname_label, so we skip it there.
        hostname_label = None
        try:
            subnet = self.network_client.get_subnet(subnet_id).data
            if getattr(subnet, "dns_label", None):
                hostname_label = sanitize_dns_label(instance_name)
        except Exception as e:
            logging.warning(
                "Could not look up subnet {} for DNS configuration: {}".format(subnet_id, e))

        freeform_tags = dict(tags or {})
        freeform_tags["yb-server-type"] = server_type
        freeform_tags["Name"] = instance_name
        if node_uuid:
            freeform_tags["node-uuid"] = node_uuid

        # When an Instance Configuration OCID is set, fetch its launch
        # details and seed a plain LaunchInstance with sticky IC settings, then
        # apply YBA overrides (shape/image/subnet/metadata/tags/...). Using
        # launch_instance_configuration cannot change those stored fields.
        if instance_template:
            instance_configuration_id = instance_template
            logging.info(
                "[app] Seeding OCI launch from Instance Configuration OCID {}"
                .format(instance_configuration_id))
            ic_launch_details = self.get_instance_configuration_launch_details(
                instance_configuration_id)
            launch_details = self._build_launch_details_from_instance_configuration(
                ic_launch_details=ic_launch_details,
                availability_domain=availability_domain,
                subnet_id=subnet_id,
                instance_name=instance_name,
                shape=shape,
                shape_config=shape_config,
                image_id=image_id,
                boot_volume_size_gb=actual_boot_size,
                assign_public_ip=assign_public_ip,
                hostname_label=hostname_label,
                metadata=metadata,
                freeform_tags=freeform_tags,
                fault_domain=fault_domain
            )
        else:
            launch_details = LaunchInstanceDetails(
                compartment_id=self.compartment_id,
                availability_domain=availability_domain,
                fault_domain=fault_domain,
                shape=shape,
                shape_config=shape_config,
                display_name=instance_name,
                source_details=InstanceSourceViaImageDetails(
                    image_id=image_id,
                    boot_volume_size_in_gbs=actual_boot_size
                ),
                create_vnic_details=CreateVnicDetails(
                    subnet_id=subnet_id,
                    assign_public_ip=assign_public_ip,
                    display_name="{}-vnic".format(instance_name),
                    hostname_label=hostname_label
                ),
                metadata=metadata,
                freeform_tags=freeform_tags
            )

        if capacity_reservation_id:
            template_reservation_id = getattr(launch_details, "capacity_reservation_id", None)
            if template_reservation_id and template_reservation_id != capacity_reservation_id:
                logging.info(
                    "[app] Keeping capacity reservation {} from the instance template instead "
                    "of {}".format(template_reservation_id, capacity_reservation_id))
            else:
                logging.info("[app] Using capacity reservation {}".format(capacity_reservation_id))
                launch_details.capacity_reservation_id = capacity_reservation_id

        logging.info("[app] Creating OCI instance {}".format(instance_name))
        try:
            response = self.compute_client.launch_instance(launch_details)
        except oci.exceptions.ServiceError as e:
            if e.status != 404:
                raise
            # OCI rejects a launch from a Marketplace image version the compartment is not
            # subscribed to with this generic error, which names neither the image nor the cause.
            raise YBOpsRuntimeError(
                "OCI could not launch instance {} from image {}: {}. If the image is from the OCI "
                "Marketplace, subscribe the compartment to that image version first, for example "
                "by accepting its terms in the OCI Console.".format(
                    instance_name, image_id, e.message)) from e

        instance = response.data
        created_volume_ids = []

        try:
            instance = self._wait_for_instance_state(instance.id, OCI_INSTANCE_RUNNING)

            if num_volumes and num_volumes > 0 and not is_local_nvme_shape(shape):
                volume_tags = dict(freeform_tags) if freeform_tags else {}
                for i in range(num_volumes):
                    volume = self.create_volume(
                        availability_domain=availability_domain,
                        size_in_gbs=volume_size,
                        display_name="{}-vol-{}".format(instance_name, i),
                        volume_type=volume_type,
                        tags=volume_tags
                    )
                    created_volume_ids.append(volume.id)
                    self.attach_volume(instance.id, volume.id)

            host_info = self._wait_for_instance_network(instance.id, instance_name, region)
            return host_info
        except Exception:
            logging.error(
                "Instance creation failed partially for {}, cleaning up instance {} "
                "and {} volume(s)".format(instance_name, instance.id, len(created_volume_ids)))
            try:
                # Detaches and deletes the attached data volumes before terminating.
                # OCI rejects deleting a volume that is still attached, and instance
                # termination only detaches data volumes, it does not delete them.
                self.terminate_instance(instance.id)
            except Exception as term_err:
                logging.warning(
                    "Failed to cleanup instance {}: {}".format(instance.id, term_err))
            # Catches volumes that were created but never attached, and any the
            # termination path could not delete.
            for vol_id in created_volume_ids:
                try:
                    self.delete_volume(vol_id)
                except oci.exceptions.ServiceError as vol_err:
                    if vol_err.status != 404:
                        logging.warning(
                            "Failed to cleanup volume {}: {}".format(vol_id, vol_err))
                except Exception as vol_err:
                    logging.warning(
                        "Failed to cleanup volume {}: {}".format(vol_id, vol_err))
            raise

    def _wait_for_instance_network(self, instance_id, instance_name, region, timeout=120):
        start_time = time.time()
        while time.time() - start_time < timeout:
            instance = self.compute_client.get_instance(instance_id).data
            vnic_attachments = self.compute_client.list_vnic_attachments(
                self.compartment_id, instance_id=instance_id).data

            for attachment in vnic_attachments:
                if attachment.lifecycle_state == "ATTACHED":
                    vnic = self.network_client.get_vnic(attachment.vnic_id).data
                    if vnic.private_ip:
                        tags = instance.freeform_tags or {}
                        return {
                            "id": instance.id,
                            "name": instance.display_name,
                            "public_ip": vnic.public_ip,
                            "private_ip": vnic.private_ip,
                            "private_dns": self._get_private_dns(vnic),
                            "region": region,
                            "zone": instance.availability_domain,
                            "instance_type": instance.shape,
                            "server_type": tags.get("yb-server-type", "unknown"),
                            "instance_state": instance.lifecycle_state,
                            "subnet": vnic.subnet_id,
                            "node_uuid": tags.get("node-uuid"),
                            "is_running": instance.lifecycle_state == OCI_INSTANCE_RUNNING
                        }
            time.sleep(5)

        raise YBOpsRuntimeError(
            "Timeout waiting for VNIC to be attached for instance {}".format(instance_name))

    def get_instance(self, instance_id):
        return self.compute_client.get_instance(instance_id).data

    def _get_private_dns(self, vnic, subnet_cache=None):
        """Build the VCN-internal FQDN for a VNIC, or None if DNS is not enabled.

        OCI exposes the fully qualified domain name as
        <hostname_label>.<subnet_domain_name>, where subnet_domain_name already
        includes the subnet DNS label, the VCN DNS label and the oraclevcn.com
        domain (e.g. "subnet1.vcn1.oraclevcn.com"). Returns None when the VNIC
        has no hostname label or the subnet has DNS disabled.
        """
        hostname_label = getattr(vnic, "hostname_label", None)
        if not hostname_label:
            return None

        subnet_id = vnic.subnet_id
        subnet_domain_name = None
        if subnet_cache is not None and subnet_id in subnet_cache:
            subnet_domain_name = subnet_cache[subnet_id]
        else:
            try:
                subnet = self.network_client.get_subnet(subnet_id).data
                subnet_domain_name = getattr(subnet, "subnet_domain_name", None)
            except Exception as e:
                logging.warning(
                    "Could not look up subnet {} for DNS name: {}".format(subnet_id, e))
            if subnet_cache is not None:
                subnet_cache[subnet_id] = subnet_domain_name

        if not subnet_domain_name:
            return None
        return "{}.{}".format(hostname_label, subnet_domain_name.rstrip("."))

    def get_instances(self, region=None, search_pattern=None, compartment_id=None,
                      get_all=False, node_uuid=None):
        if region:
            self.set_region(region)

        comp_id = compartment_id or self.compartment_id
        instances = self._list_all(self.compute_client.list_instances, comp_id)

        results = []
        subnet_cache = {}
        for instance in instances:
            if search_pattern and search_pattern not in instance.display_name:
                continue

            if node_uuid:
                instance_uuid = (instance.freeform_tags or {}).get("node-uuid")
                if instance_uuid != node_uuid:
                    continue

            if instance.lifecycle_state in (OCI_INSTANCE_TERMINATED, OCI_INSTANCE_TERMINATING):
                continue

            vnic_attachments = self.compute_client.list_vnic_attachments(
                comp_id, instance_id=instance.id).data

            private_ip = None
            public_ip = None
            subnet_id = None
            private_dns = None

            for attachment in vnic_attachments:
                if attachment.lifecycle_state == "ATTACHED":
                    vnic = self.network_client.get_vnic(attachment.vnic_id).data
                    private_ip = vnic.private_ip
                    public_ip = vnic.public_ip
                    subnet_id = vnic.subnet_id
                    private_dns = self._get_private_dns(vnic, subnet_cache=subnet_cache)
                    break

            inst_tags = instance.freeform_tags or {}
            host_info = {
                "id": instance.id,
                "name": instance.display_name,
                "public_ip": public_ip,
                "private_ip": private_ip,
                "private_dns": private_dns,
                "region": region or instance.region,
                "zone": instance.availability_domain,
                "instance_type": instance.shape,
                "server_type": inst_tags.get("yb-server-type", "unknown"),
                "instance_state": instance.lifecycle_state,
                "subnet": subnet_id,
                "node_uuid": inst_tags.get("node-uuid"),
                "is_running": instance.lifecycle_state == OCI_INSTANCE_RUNNING
            }
            results.append(host_info)

        if not get_all and results:
            return results[0]
        return results if get_all else None

    def terminate_instance(self, instance_id, preserve_boot_volume=False,
                           delete_data_volumes=True):
        # Delete attached data volumes before terminating instance
        # Need to do this manually
        if delete_data_volumes:
            self._delete_attached_volumes(instance_id)

        self.compute_client.terminate_instance(
            instance_id,
            preserve_boot_volume=preserve_boot_volume
        )
        self._wait_for_instance_state(instance_id, OCI_INSTANCE_TERMINATED, allow_not_found=True)

    def _delete_attached_volumes(self, instance_id):
        """Delete all block volumes attached to an instance (not boot volume)."""
        try:
            attachments = self.get_volume_attachments(instance_id=instance_id)
            for attachment in attachments:
                if attachment.lifecycle_state == "ATTACHED":
                    volume_id = attachment.volume_id
                    logging.info("Detaching and deleting volume {} from instance {}".format(
                        volume_id, instance_id))
                    try:
                        self.detach_volume(attachment.id)
                        self._wait_for_attachment_detached(attachment.id)
                        self.delete_volume(volume_id)
                        logging.info("Deleted volume {}".format(volume_id))
                    except Exception as e:
                        logging.warning("Failed to delete volume {}: {}".format(volume_id, e))
        except Exception as e:
            logging.warning("Failed to list volume attachments for instance {}: {}".format(
                instance_id, e))

    def _wait_for_attachment_detached(self, attachment_id, timeout=120):
        """Wait for a volume attachment to be detached."""
        start_time = time.time()
        while time.time() - start_time < timeout:
            try:
                attachment = self.compute_client.get_volume_attachment(attachment_id).data
                if attachment.lifecycle_state == "DETACHED":
                    return
            except oci.exceptions.ServiceError as e:
                if e.status == 404:
                    return  # Attachment already gone
                raise
            time.sleep(5)
        logging.warning("Timeout waiting for attachment {} to detach".format(attachment_id))

    def stop_instance(self, instance_id):
        self.compute_client.instance_action(instance_id, "STOP")
        return self._wait_for_instance_state(instance_id, OCI_INSTANCE_STOPPED)

    @oci_instance_action_conflict_retry
    def _invoke_instance_action(self, instance_id, action):
        self.compute_client.instance_action(instance_id, action)

    def start_instance(self, instance_id):
        self._invoke_instance_action(instance_id, "START")
        return self._wait_for_instance_state(instance_id, OCI_INSTANCE_RUNNING)

    @staticmethod
    def _reservation_to_join(instance, capacity_reservation_id):
        """Returns capacity_reservation_id unless the instance is in another reservation.

        YBA detaches the instances of its reservation when it deletes it, so an instance moved
        out of a customer or default reservation would end up in none.
        """
        current = getattr(instance, "capacity_reservation_id", None)
        if current and current != capacity_reservation_id:
            logging.info(
                "[app] Leaving instance {} in capacity reservation {} instead of {}".format(
                    instance.id, current, capacity_reservation_id))
            return None
        return capacity_reservation_id

    def _update_instance_joining_reservation(self, instance_id, details):
        """OCI answers 409 while another instance is joining or leaving the reservation."""
        deadline = time.time() + CAPACITY_RESERVATION_JOIN_TIMEOUT_SECONDS
        while True:
            try:
                return self.compute_client.update_instance(instance_id, details)
            except oci.exceptions.ServiceError as e:
                if e.status != 409 or time.time() >= deadline:
                    raise
                logging.info("[app] Capacity reservation {} or instance {} is busy, retrying: "
                             "{}".format(details.capacity_reservation_id, instance_id, e.message))
            time.sleep(random.uniform(5, 15))

    def set_capacity_reservation(self, instance_id, capacity_reservation_id):
        instance = self.get_instance(instance_id)
        if getattr(instance, "capacity_reservation_id", None) == capacity_reservation_id:
            return instance
        if not self._reservation_to_join(instance, capacity_reservation_id):
            return instance
        # OCI may reboot a running instance to move it.
        if instance.lifecycle_state != OCI_INSTANCE_STOPPED:
            raise YBOpsRuntimeError(
                "Instance {} cannot join a capacity reservation from state {}".format(
                    instance_id, instance.lifecycle_state))
        logging.info("[app] Moving instance {} into capacity reservation {}".format(
            instance_id, capacity_reservation_id))
        self._update_instance_joining_reservation(
            instance_id, UpdateInstanceDetails(capacity_reservation_id=capacity_reservation_id))
        # update_instance returns while the instance is still UPDATING.
        return self._wait_for_instance_state(
            instance_id,
            OCI_INSTANCE_STOPPED,
            ready_check=lambda current: (
                getattr(current, "capacity_reservation_id", None) == capacity_reservation_id))

    def reboot_instance(self, instance_id):
        self.compute_client.instance_action(instance_id, "RESET")
        return self._wait_for_instance_state(instance_id, OCI_INSTANCE_RUNNING)

    def change_instance_type(self, instance_id, new_shape, ocpus=None, memory_in_gbs=None,
                             capacity_reservation_id=None):
        if capacity_reservation_id:
            capacity_reservation_id = self._reservation_to_join(
                self.get_instance(instance_id), capacity_reservation_id)
        shape_config = None
        if "Flex" in new_shape:
            if ocpus is None or memory_in_gbs is None:
                current_config = getattr(
                    self.get_instance(instance_id), "shape_config", None)
                if current_config:
                    if ocpus is None:
                        ocpus = getattr(current_config, "ocpus", None)
                    if memory_in_gbs is None:
                        memory_in_gbs = getattr(current_config, "memory_in_gbs", None)
            if ocpus is None or memory_in_gbs is None:
                raise YBOpsRuntimeError(
                    "OCPUs and memory are required to change instance {} to Flex shape {} "
                    "(ocpus={}, memory_in_gbs={})".format(
                        instance_id, new_shape, ocpus, memory_in_gbs))
            shape_config = UpdateInstanceShapeConfigDetails(
                ocpus=ocpus,
                memory_in_gbs=memory_in_gbs
            )

        update_details = UpdateInstanceDetails(
            shape=new_shape,
            shape_config=shape_config,
            capacity_reservation_id=capacity_reservation_id
        )
        if capacity_reservation_id:
            self._update_instance_joining_reservation(instance_id, update_details)
        else:
            self.compute_client.update_instance(instance_id, update_details)

        def shape_ready(instance):
            if instance.shape != new_shape:
                return False
            if capacity_reservation_id and (
                    getattr(instance, "capacity_reservation_id", None) != capacity_reservation_id):
                return False
            if shape_config is None:
                return True
            current = getattr(instance, "shape_config", None)
            if current is None:
                return False
            return (float(getattr(current, "ocpus", -1)) == float(ocpus)
                    and float(getattr(current, "memory_in_gbs", -1)) == float(memory_in_gbs))

        # A Flex resize keeps the same shape name, so waiting only for the name returns before
        # the new OCPU count or reservation association has landed.
        return self._wait_for_instance_state(
            instance_id,
            OCI_INSTANCE_STOPPED,
            ready_check=shape_ready)

    def replace_boot_volume(self, instance_id, image_id, force=False):
        """Replaces the boot volume of an instance with one OCI generates from image_id.

        The current boot volume is kept, carrying the node's universe-uuid and node-uuid tags, so
        it can still be recovered if the node fails later in the upgrade, and
        delete_detached_boot_volumes can find it afterwards.
        Unless force is set, a boot volume already created from image_id is not replaced again.
        The instance ends in the state it was in before the call.
        """
        instance = self.get_instance(instance_id)
        work_request_client = self._build_client(WorkRequestClient)
        # A replacement started by an earlier call may outlive that call's wait. Finish waiting for
        # it so the checks below see its result.
        for pending in self._list_all(
                work_request_client.list_work_requests, instance.compartment_id,
                resource_id=instance_id):
            if pending.status not in OCI_WORK_REQUEST_TERMINAL_STATES:
                logging.info("[app] Waiting for {} work request {} on instance {}".format(
                    pending.operation_type, pending.id, instance_id))
                self._wait_for_work_request(work_request_client, pending.id)

        boot_volume = self._get_attached_boot_volume(instance)
        # The VPUs/GB to keep. A volume from image_id still at OCI's default may come from an
        # earlier call that failed before setting them. The volume it replaced, kept with the
        # node's tags, still has them.
        vpus_per_gb = boot_volume.vpus_per_gb
        if (boot_volume.image_id == image_id
                and boot_volume.vpus_per_gb == OCI_DEFAULT_BOOT_VOLUME_VPUS_PER_GB):
            previous_boot_volume = self._get_previous_boot_volume(instance, boot_volume)
            if previous_boot_volume:
                vpus_per_gb = previous_boot_volume.vpus_per_gb
        if not force and boot_volume.image_id == image_id:
            logging.info("[app] Boot volume {} of instance {} is already from image {}".format(
                boot_volume.id, instance_id, image_id))
            self._set_boot_volume_vpus(boot_volume, vpus_per_gb)
            return

        tags = dict(boot_volume.freeform_tags or {})
        instance_tags = instance.freeform_tags or {}
        for key in NODE_TAG_KEYS:
            if key in instance_tags:
                tags[key] = instance_tags[key]
        # Boot volumes YBA launches already carry these, and OCI rejects an update that changes
        # nothing.
        if tags != (boot_volume.freeform_tags or {}):
            self.blockstorage_client.update_boot_volume(
                boot_volume.id, UpdateBootVolumeDetails(freeform_tags=tags))

        # Without these OCI sizes the new volume to the image default and drops the
        # customer-managed key. OCI rejects explicit sizes below MIN_BOOT_VOLUME_SIZE_GB, so boot
        # volumes left at an image's default of about 47 GB grow to it.
        details = UpdateInstanceDetails(
            source_details=UpdateInstanceSourceViaImageDetails(
                image_id=image_id,
                boot_volume_size_in_gbs=max(boot_volume.size_in_gbs, MIN_BOOT_VOLUME_SIZE_GB),
                kms_key_id=boot_volume.kms_key_id,
                is_preserve_boot_volume_enabled=True))
        logging.info("[app] Replacing boot volume {} of instance {} with image {}".format(
            boot_volume.id, instance_id, image_id))
        response = self.compute_client.update_instance(instance_id, details)
        work_request_id = response.headers.get("opc-work-request-id")
        if not work_request_id:
            raise YBOpsRuntimeError(
                "OCI returned no work request for the boot volume replacement of "
                "instance {}".format(instance_id))

        work_request = self._wait_for_work_request(work_request_client, work_request_id)
        if work_request.status != "SUCCEEDED":
            errors = self._list_all(
                work_request_client.list_work_request_errors, work_request_id)
            raise YBOpsRuntimeError(
                "Boot volume replacement of instance {} ended {}: {}".format(
                    instance_id, work_request.status, "; ".join(e.message for e in errors)))

        # The replacement can't set VPUs/GB, so OCI creates the new volume at its default of 10.
        # Put back the old volume's, which may have been changed in OCI.
        self._set_boot_volume_vpus(self._get_attached_boot_volume(instance), vpus_per_gb)

    def _set_boot_volume_vpus(self, boot_volume, vpus_per_gb):
        if vpus_per_gb is None or boot_volume.vpus_per_gb == vpus_per_gb:
            return
        # OCI rejects the change with 409 while a new volume is still copying its image.
        if boot_volume.is_hydrated is False:
            self._wait_for_boot_volume_hydration(boot_volume.id)
        logging.info("[app] Setting boot volume {} to {} VPUs/GB".format(
            boot_volume.id, vpus_per_gb))
        self.blockstorage_client.update_boot_volume(
            boot_volume.id, UpdateBootVolumeDetails(vpus_per_gb=vpus_per_gb))
        # The volume stays AVAILABLE while OCI applies the change.
        start_time = time.time()
        while (self.blockstorage_client.get_boot_volume(boot_volume.id).data.vpus_per_gb
               != vpus_per_gb):
            if time.time() - start_time >= 300:
                raise YBOpsRuntimeError(
                    "Timeout waiting for boot volume {} to reach {} VPUs/GB".format(
                        boot_volume.id, vpus_per_gb))
            time.sleep(5)

    def _wait_for_boot_volume_hydration(self, boot_volume_id):
        logging.info("[app] Waiting for boot volume {} to finish hydrating".format(boot_volume_id))
        start_time = time.time()
        while self.blockstorage_client.get_boot_volume(boot_volume_id).data.is_hydrated is False:
            if time.time() - start_time >= BOOT_VOLUME_HYDRATION_TIMEOUT_SECONDS:
                raise YBOpsRuntimeError(
                    "Timeout waiting for boot volume {} to finish hydrating".format(
                        boot_volume_id))
            time.sleep(10)

    def _get_previous_boot_volume(self, instance, boot_volume):
        """The newest boot volume kept for the node that is older than boot_volume."""
        instance_tags = instance.freeform_tags or {}
        # Without both, the tags can match other nodes' boot volumes.
        if not all(key in instance_tags for key in NODE_TAG_KEYS):
            return None
        tags = {key: instance_tags[key] for key in NODE_TAG_KEYS}
        older = [
            v for v in self._list_node_boot_volumes(
                instance.availability_domain, instance.compartment_id, tags)
            if v.time_created < boot_volume.time_created]
        return max(older, key=lambda v: v.time_created, default=None)

    def _list_node_boot_volumes(self, availability_domain, compartment_id, tags):
        """AVAILABLE boot volumes that carry all of tags."""
        boot_volumes = self._list_all(
            self.blockstorage_client.list_boot_volumes,
            availability_domain=availability_domain, compartment_id=compartment_id)
        return [
            v for v in boot_volumes
            if v.lifecycle_state == "AVAILABLE"
            and all((v.freeform_tags or {}).get(k) == tag for k, tag in tags.items())]

    def _get_attached_boot_volume(self, instance):
        attachments = self._list_all(
            self.compute_client.list_boot_volume_attachments,
            instance.availability_domain, instance.compartment_id, instance_id=instance.id)
        attached = [a for a in attachments if a.lifecycle_state == "ATTACHED"]
        if not attached:
            # OCI does not guarantee its rollback of a failed replacement succeeds.
            raise YBOpsRuntimeError(
                "Instance {} has no attached boot volume, possibly left by a failed "
                "replacement. Reattach its boot volume before retrying.".format(instance.id))
        return self.blockstorage_client.get_boot_volume(attached[0].boot_volume_id).data

    def delete_detached_boot_volumes(self, availability_domain, tags, volume_ids=None):
        """Deletes detached boot volumes that match tags, such as those replace_boot_volume kept.

        OCI allows only 10 freeform tags per resource, and YBA nodes can use all of them, so kept
        boot volumes carry no marker of their own.
        """
        if not tags:
            raise YBOpsRuntimeError("Tags are required to select boot volumes to delete")
        availability_domain = self.resolve_availability_domain(availability_domain)
        deleted = []
        for boot_volume in self._list_node_boot_volumes(
                availability_domain, self.compartment_id, tags):
            if volume_ids and boot_volume.id not in volume_ids:
                continue
            attachments = self._list_all(
                self.compute_client.list_boot_volume_attachments,
                availability_domain, self.compartment_id, boot_volume_id=boot_volume.id)
            if any(a.lifecycle_state in ("ATTACHING", "ATTACHED") for a in attachments):
                continue
            logging.info("[app] Deleting detached boot volume {} ({})".format(
                boot_volume.display_name, boot_volume.id))
            self.blockstorage_client.delete_boot_volume(boot_volume.id)
            deleted.append(boot_volume.id)
        return deleted

    def create_volume(self, availability_domain, size_in_gbs, display_name=None,
                      volume_type=OCI_VOLUME_TYPE_BALANCED, vpus_per_gb=None, tags=None):
        if vpus_per_gb is None:
            if volume_type in (OCI_VOLUME_TYPE_HIGH_PERFORMANCE, OCI_VOLUME_TYPE_HIGHER_PERF):
                vpus_per_gb = 20
            elif volume_type == OCI_VOLUME_TYPE_ULTRA_HIGH_PERFORMANCE:
                vpus_per_gb = 30
            elif volume_type == OCI_VOLUME_TYPE_LOWER_COST:
                vpus_per_gb = 0
            else:
                vpus_per_gb = 10

        volume_details = CreateVolumeDetails(
            compartment_id=self.compartment_id,
            availability_domain=availability_domain,
            size_in_gbs=size_in_gbs,
            display_name=display_name,
            vpus_per_gb=vpus_per_gb,
            freeform_tags=tags
        )
        response = self.blockstorage_client.create_volume(volume_details)
        return self._wait_for_volume_state(response.data.id, "AVAILABLE")

    def attach_volume(self, instance_id, volume_id, device_path=None):
        attach_details = AttachParavirtualizedVolumeDetails(
            instance_id=instance_id,
            volume_id=volume_id,
            display_name="attachment-{}".format(volume_id[-8:]),
            device=device_path,
            is_read_only=False,
            is_shareable=False
        )
        response = self.compute_client.attach_volume(attach_details)
        return self._wait_for_attachment_state(response.data.id, "ATTACHED")

    def detach_volume(self, attachment_id):
        self.compute_client.detach_volume(attachment_id)

    def delete_volume(self, volume_id):
        self.blockstorage_client.delete_volume(volume_id)

    def get_volume_attachments(self, instance_id=None, compartment_id=None):
        comp_id = compartment_id or self.compartment_id
        return self._list_all(
            self.compute_client.list_volume_attachments,
            comp_id, instance_id=instance_id)

    def update_volume_size(self, volume_id, new_size_in_gbs):
        from oci.core.models import UpdateVolumeDetails
        # A retry can find the earlier resize still running, or the volume already resized. OCI
        # only accepts a larger size.
        volume = self._wait_for_volume_state(volume_id, "AVAILABLE")
        if volume.size_in_gbs >= new_size_in_gbs:
            return
        update_details = UpdateVolumeDetails(size_in_gbs=new_size_in_gbs)
        self.blockstorage_client.update_volume(volume_id, update_details)
        # The resize is asynchronous.
        self._wait_for_volume_state(
            volume_id, "AVAILABLE",
            ready_check=lambda volume: volume.size_in_gbs >= new_size_in_gbs)

    def list_volumes_by_tags(self, tags, compartment_id=None):
        comp_id = compartment_id or self.compartment_id
        volumes = self._list_all(
            self.blockstorage_client.list_volumes, compartment_id=comp_id)
        matching_volumes = []
        for volume in volumes:
            if volume.lifecycle_state not in ("AVAILABLE", "PROVISIONING"):
                continue
            if volume.freeform_tags:
                matches = all(
                    volume.freeform_tags.get(k) == v for k, v in tags.items()
                )
                if matches:
                    matching_volumes.append(volume)
        return matching_volumes

    def modify_tags(self, instance_id, tags_to_add=None, tags_to_remove=None):
        instance = self.get_instance(instance_id)
        current_tags = dict(instance.freeform_tags) if instance.freeform_tags else {}

        if tags_to_remove:
            for tag in tags_to_remove:
                current_tags.pop(tag, None)

        if tags_to_add:
            current_tags.update(tags_to_add)

        update_details = UpdateInstanceDetails(freeform_tags=current_tags)
        self.compute_client.update_instance(instance_id, update_details)

    def get_dns_zone(self, zone_id):
        return self.dns_client.get_zone(zone_id).data

    def upsert_dns_record_set(self, zone_id, domain_name_prefix, ip_list):
        fqdn = "{}.{}".format(domain_name_prefix, self.get_dns_zone(zone_id).name)
        records = [
            RecordDetails(domain=fqdn, rtype="A", rdata=ip, ttl=DNS_RECORD_SET_TTL)
            for ip in ip_list
        ]
        logging.info("[app] Setting {} A record(s) on {}".format(len(records), fqdn))
        self.dns_client.update_domain_records(
            zone_id, fqdn, UpdateDomainRecordsDetails(items=records))

    def delete_dns_record_set(self, zone_id, domain_name_prefix):
        try:
            fqdn = "{}.{}".format(domain_name_prefix, self.get_dns_zone(zone_id).name)
            logging.info("[app] Deleting records on {}".format(fqdn))
            self.dns_client.delete_domain_records(zone_id, fqdn)
        except oci.exceptions.ServiceError as e:
            # A zone or record that is already gone must not wedge universe destroy.
            if e.status == 404:
                logging.warning(
                    "[app] DNS zone {} or its records for {} not found; "
                    "nothing to delete".format(zone_id, domain_name_prefix))
                return
            raise

    def get_console_history(self, instance_id):
        details = CaptureConsoleHistoryDetails(instance_id=instance_id)
        response = self.compute_client.capture_console_history(details)

        history_id = response.data.id
        for _ in range(30):
            history = self.compute_client.get_console_history(history_id).data
            if history.lifecycle_state == "SUCCEEDED":
                content = self.compute_client.get_console_history_content(history_id).data
                return content.decode() if isinstance(content, bytes) else content
            time.sleep(2)
        return ""

    def _wait_for_instance_state(
            self, instance_id, target_state, timeout=600, allow_not_found=False,
            ready_check=None):
        start_time = time.time()
        while time.time() - start_time < timeout:
            try:
                instance = self.compute_client.get_instance(instance_id).data
                if instance.lifecycle_state == target_state:
                    if ready_check is None or ready_check(instance):
                        return instance
                if instance.lifecycle_state == OCI_INSTANCE_TERMINATED:
                    if allow_not_found:
                        return None
                    raise YBOpsRuntimeError(
                        "Instance {} terminated unexpectedly".format(instance_id))
            except oci.exceptions.ServiceError as e:
                if e.status == 404 and allow_not_found:
                    return None
                raise
            time.sleep(10)
        raise YBOpsRuntimeError(
            "Timeout waiting for instance {} to reach state {}".format(
                instance_id, target_state))

    def _wait_for_work_request(self, work_request_client, work_request_id,
                               timeout=BOOT_VOLUME_REPLACEMENT_TIMEOUT_SECONDS):
        start_time = time.time()
        while time.time() - start_time < timeout:
            work_request = work_request_client.get_work_request(work_request_id).data
            if work_request.status in OCI_WORK_REQUEST_TERMINAL_STATES:
                return work_request
            time.sleep(10)
        raise YBOpsRuntimeError(
            "Timeout waiting for work request {} to finish".format(work_request_id))

    def _wait_for_volume_state(self, volume_id, target_state, timeout=300, ready_check=None):
        start_time = time.time()
        last_seen = None
        while time.time() - start_time < timeout:
            volume = self.blockstorage_client.get_volume(volume_id).data
            if volume.lifecycle_state == target_state:
                if ready_check is None or ready_check(volume):
                    return volume
            last_seen = "{} at {} GB".format(volume.lifecycle_state, volume.size_in_gbs)
            time.sleep(5)
        raise YBOpsRuntimeError(
            "Timeout waiting for volume {} to reach state {}, last seen {}".format(
                volume_id, target_state, last_seen))

    def _wait_for_attachment_state(self, attachment_id, target_state, timeout=300):
        start_time = time.time()
        while time.time() - start_time < timeout:
            attachment = self.compute_client.get_volume_attachment(attachment_id).data
            if attachment.lifecycle_state == target_state:
                return attachment
            time.sleep(5)
        raise YBOpsRuntimeError(
            "Timeout waiting for attachment {} to reach state {}".format(
                attachment_id, target_state))

    def _wait_for_resource_state(self, get_func, resource_id, target_state, timeout=300):
        start_time = time.time()
        while time.time() - start_time < timeout:
            resource = get_func(resource_id).data
            if resource.lifecycle_state == target_state:
                return resource
            time.sleep(5)
        raise YBOpsRuntimeError(
            "Timeout waiting for resource {} to reach state {}".format(resource_id, target_state))

    def network(self, per_region_meta=None):
        return OciNetworkManager(self, per_region_meta)


class OciNetworkManager:

    def __init__(self, admin, per_region_meta=None):
        self.admin = admin
        self.per_region_meta = per_region_meta or {}

    def bootstrap(self, region):
        self.admin.set_region(region)

        vcn_id = self.per_region_meta.get("vpcId")
        if not vcn_id:
            vcn = self.admin.create_vcn(region)
            vcn_id = vcn.id

        subnet_id = None
        az_to_subnets = self.per_region_meta.get("azToSubnetIds", {})
        if not az_to_subnets:
            vcn = self.admin.get_vcn(vcn_id)
            subnet = self.admin.create_subnet(
                vcn_id,
                cidr_block="10.0.1.0/24"
            )
            subnet_id = subnet.id
            az_to_subnets["default"] = subnet_id

        return {
            "vpcId": vcn_id,
            "azToSubnetIds": az_to_subnets,
            "customSecurityGroupId": self.per_region_meta.get("customSecurityGroupId")
        }

    def cleanup(self, region):
        self.admin.set_region(region)

        vcn_id = self.per_region_meta.get("vpcId")
        if vcn_id:
            subnets = self.admin.get_subnets(vcn_id=vcn_id)
            for subnet in subnets:
                try:
                    self.admin.delete_subnet(subnet.id)
                except Exception as e:
                    logging.warning("Failed to delete subnet {}: {}".format(subnet.id, str(e)))

            try:
                self.admin.delete_vcn(vcn_id)
            except Exception as e:
                logging.warning("Failed to delete VCN {}: {}".format(vcn_id, str(e)))

    def get_zone_to_subnets(self, vcn_id, region):
        self.admin.set_region(region)

        result = {"zones": [], "subnetworks": {}}

        ads = self.admin.get_availability_domains()
        result["zones"] = ads

        if vcn_id:
            subnets = self.admin.get_subnets(vcn_id=vcn_id)
            for subnet in subnets:
                ad = subnet.availability_domain or "regional"
                if ad not in result["subnetworks"]:
                    result["subnetworks"][ad] = []
                result["subnetworks"][ad].append({
                    "id": subnet.id,
                    "name": subnet.display_name,
                    "cidr": subnet.cidr_block
                })

        return result

    def to_components(self):
        return {
            "vpcId": self.per_region_meta.get("vpcId"),
            "azToSubnetIds": self.per_region_meta.get("azToSubnetIds", {}),
            "customSecurityGroupId": self.per_region_meta.get("customSecurityGroupId")
        }


class OciMetadata:

    METADATA_URL = "http://169.254.169.254/opc/v2"
    METADATA_HEADERS = {"Authorization": "Bearer Oracle"}

    @classmethod
    def get_metadata(cls, path=""):
        try:
            url = "{}/{}".format(cls.METADATA_URL, path.lstrip("/"))
            response = requests.get(url, headers=cls.METADATA_HEADERS, timeout=3)
            response.raise_for_status()
            return response.json()
        except requests.exceptions.ConnectionError:
            logging.info("Not running on OCI instance (metadata service unreachable)")
            return None
        except requests.exceptions.Timeout:
            logging.info("OCI metadata service timed out")
            return None

    @classmethod
    def get_instance_info(cls):
        return cls.get_metadata("instance")

    @classmethod
    def get_region(cls):
        info = cls.get_instance_info()
        return info.get("region") if info else None

    @classmethod
    def get_availability_domain(cls):
        info = cls.get_instance_info()
        return info.get("availabilityDomain") if info else None
