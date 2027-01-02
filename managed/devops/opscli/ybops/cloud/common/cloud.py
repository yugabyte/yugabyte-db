#!/usr/bin/env python
#
# Copyright 2019 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

import logging
import os
import re
import shlex
import stat
import socket
import tempfile
import time

import yaml
from enum import Enum
from ybops.cloud.common.base import AbstractCommandParser
from ybops.utils import (YB_HOME_DIR, YBOpsRuntimeError, get_datafile_path,
                         get_internal_datafile_path)
from ybops.utils.remote_shell import (copy_to_tmp, wait_for_server, get_host_port_user,
                                      RemoteShell)
from ybops.common.exceptions import YBOpsRecoverableError
from ybops.utils import remote_exec_command
from cryptography import x509
from cryptography.x509.oid import (NameOID, ExtensionOID)


def _dnsname_match(dn, hostname):
    """RFC 6125 section 6.4.3 compliant DNS name matching.

    Only a single wildcard in the left-most label is supported (e.g. *.example.com).
    Partial wildcards (www*), multiple wildcards, sole wildcards (*), and wildcards
    in any label other than the left-most are all rejected.
    """
    if not dn:
        return False
    if dn.count('*') == 0:
        return dn.lower() == hostname.lower()
    if dn.count('*') > 1:
        return False
    dn_leftmost, sep, dn_remainder = dn.partition('.')
    if not sep or dn_leftmost != '*' or '*' in dn_remainder:
        return False
    hostname_leftmost, sep, hostname_remainder = hostname.partition('.')
    if not hostname_leftmost or not sep:
        return False
    return dn_remainder.lower() == hostname_remainder.lower()


def _match_hostname(cert, hostname):
    """Replacement for ssl.match_hostname, removed in Python 3.12.

    Accepts a cert dict in the same format ssl.match_hostname expected:
      {'subjectAltName': (('DNS', '*.example.com'), ('IP Address', '1.2.3.4'), ...)}
      {'subject': ((('commonName', 'example.com'),),)}
    DNS wildcard matching follows RFC 6125 section 6.4.3 via _dnsname_match.
    IP address matching uses socket.inet_pton for exact binary comparison.
    Returns True if matched, False otherwise.
    """
    try:
        host_ip = socket.inet_pton(socket.AF_INET, hostname)
    except OSError:
        try:
            host_ip = socket.inet_pton(socket.AF_INET6, hostname)
        except (OSError, AttributeError):
            host_ip = None

    dnsnames = []
    for key, value in cert.get('subjectAltName', ()):
        if key == 'DNS':
            if host_ip is None and _dnsname_match(value, hostname):
                return True
            dnsnames.append(value)
        elif key == 'IP Address':
            if host_ip is not None:
                try:
                    if socket.inet_pton(socket.AF_INET, value.rstrip()) == host_ip:
                        return True
                except OSError:
                    try:
                        if socket.inet_pton(socket.AF_INET6, value.rstrip()) == host_ip:
                            return True
                    except (OSError, AttributeError):
                        pass
            dnsnames.append(value)
    if not dnsnames:
        for rdn in cert.get('subject', ()):
            for key, value in rdn:
                if key == 'commonName':
                    if _dnsname_match(value, hostname):
                        return True
                    dnsnames.append(value)
    return False


class InstanceState(str, Enum):
    STARTING = "starting",
    RUNNING = "running",
    STOPPING = "stopping",
    STOPPED = "stopped",
    TERMINATING = "terminating",
    TERMINATED = "terminated",
    UNKNOWN = "unknown"


class AbstractCloud(AbstractCommandParser):
    """Class that encapsulates the first layer of abstraction of commands, at the cloud level.

    This should be responsible for keeping high level data and options, as well as holding
    instances to cloud-specific structures or APIs.
    """
    BASE_IMAGE_VERSION_KEY = "base_image_version"
    DISK_RESIZE_TIMEOUT_SEC = 600
    KEY_SIZE = 2048
    PUBLIC_EXPONENT = 65537
    CERT_VALID_DURATION = 365
    YSQLSH_CERT_DIR = os.path.join(YB_HOME_DIR, ".yugabytedb")
    ROOT_CERT_NAME = "ca.crt"
    ROOT_CERT_NEW_NAME = "ca_new.crt"
    CLIENT_ROOT_NAME = "root.crt"
    CLIENT_CERT_NAME = "yugabytedb.crt"
    CLIENT_KEY_NAME = "yugabytedb.key"
    CERT_LOCATION_NODE = "node"
    CERT_LOCATION_PLATFORM = "platform"
    SERVER_RETRY_COUNT = 90
    SERVER_WAIT_SECONDS = 5
    SERVER_TIMEOUT_SECONDS = 4
    MOUNT_PATH_PREFIX = "/mnt/d"

    def __init__(self, name):
        super(AbstractCloud, self).__init__(name)
        self._wait_for_startup_script_command = None

    def init(self, args=None):
        # The metadata file name is the same internally and externally.
        metadata_filename = "{}-metadata.yml".format(self.name)
        self.metadata = {}
        # Fetch the dicts and update in order.
        # Default dict is the public metadata file.
        # Afterwards, if available, we update it with the internal version.
        for path_getter in [get_datafile_path, get_internal_datafile_path]:
            path = path_getter(metadata_filename)
            if os.path.isfile(path):
                with open(path) as ymlfile:
                    metadata = yaml.load(ymlfile, yaml.SafeLoader)
                    self.metadata.update(metadata)

    def update_metadata(self, override_filename):
        metadata_override = {}
        with open(override_filename) as yml_file:
            metadata_override = yaml.load(yml_file)
        for key in ["regions"]:
            value = metadata_override.get(key)
            if value:
                self.metadata[key] = value

    def format_sdk_error(self, e):
        """Returns a short user-facing message for an exception raised by this cloud's SDK, or
        None to show the exception's own text.
        """
        return None

    def validate_credentials(self):
        potential_env_vars = self.metadata.get('credential_vars')
        missing_var = None
        if potential_env_vars:
            for var in potential_env_vars:
                if var not in os.environ:
                    missing_var = var
                    break
        # If we found cloud credentials, then we're good to go and will explicitly use those!
        if missing_var is None:
            logging.info("Found {} cloud credentials in env.".format(self.name))
            return
        # If no cloud credentials, see if we have credentials on the machine itself.
        if self.has_machine_credentials():
            logging.info("Found {} cloud credentials in machine metadata.".format(self.name))
            return
        raise YBOpsRuntimeError(
            "Cloud {} missing {} and has no machine credentials to default to.".format(
                self.name, missing_var))

    def has_machine_credentials(self):
        return False

    def init_cloud_api(self, args=None):
        """Override to lazily initialize cloud-specific APIs and clients.
        """
        pass

    def network_bootstrap(self, args):
        """Override to do custom network bootstrap code for the respective cloud.
        """
        pass

    def network_cleanup(self, args):
        """Override to do custom network cleanup code for the respective cloud.
        """
        pass

    def get_image_by_version(self, region, version=None):
        """Override to get image using cloud-specific APIs and clients.
        """
        pass

    def add_extra_args(self):
        """Override to setup cloud-specific command line flags.
        """
        self.parser.add_argument("--region", required=False)
        self.parser.add_argument("--zone", required=False)
        self.parser.add_argument("--network", required=False)

    def add_subcommand(self, command):
        """Subclass override to set a reference to the cloud into the subcommands we add.
        """
        command.cloud = self
        super(AbstractCloud, self).add_subcommand(command)

    def run_control_script(self, process, command, args, extra_vars, host_info):
        updated_vars = {
            "process": process,
            "command": command,
            "ssh2_enabled": args.ssh2_enabled,
        }
        if args.systemd_services:
            updated_vars.update({"systemd_services": args.systemd_services})
        updated_vars.update(extra_vars)

        if args.num_volumes:
            volume_cnt = RemoteShell(updated_vars).check_exec_command(
                "df | awk '{{print $6}}' | egrep '^{}[0-9]+' | wc -l".format(
                    AbstractCloud.MOUNT_PATH_PREFIX
                )
            )
            if int(volume_cnt) < int(args.num_volumes):
                raise YBOpsRuntimeError(
                    "Not all data volumes attached: needed {} found {}".format(
                        args.num_volumes, volume_cnt
                    )
                )

        if process == "thirdparty" or process == "platform-services":
            return

        if os.environ.get("YB_USE_FABRIC", False):
            file_path = os.path.join(YB_HOME_DIR, "bin/yb-server-ctl.sh")
            RemoteShell(updated_vars).check_exec_command(
                "{} {} {}".format(file_path, process, command)
            )

    def initYSQL(self, master_addresses, connect_options, args):
        # TODO Looks like this is not used.
        remote_shell = RemoteShell(connect_options)
        init_db_path = os.path.join(YB_HOME_DIR, "tserver/postgres/bin/initdb")
        remote_shell.check_exec_command(
            "bash -c \"YB_ENABLED_IN_POSTGRES=1 FLAGS_pggate_master_addresses={} "
            "{} -D {}/yb_pg_initdb_tmp_data_dir "
            "-U postgres\"".format(master_addresses, init_db_path, args.remote_tmp_dir)
        )

    def execute_boot_script(self, args, extra_vars):
        dest_path = os.path.join(args.remote_tmp_dir, os.path.basename(args.boot_script))

        # Make it executable, in case it isn't one.
        st = os.stat(args.boot_script)
        os.chmod(args.boot_script, st.st_mode | stat.S_IEXEC)

        copy_to_tmp(extra_vars, args.boot_script, remote_tmp_dir=args.remote_tmp_dir)

        cmd = "sudo {}".format(dest_path)
        rc, stdout, stderr = remote_exec_command(extra_vars, cmd)
        if rc:
            raise YBOpsRecoverableError(
                "[app] Could not run bootscript {} {}".format(stdout, stderr))

    def configure_secondary_interface(self, args, extra_vars, subnet_cidr, server_ports):
        logging.info("[app] Configuring second NIC")
        subnet_network, subnet_netmask = subnet_cidr.split('/')
        # Copy and run script to configure routes
        copy_to_tmp(extra_vars, get_datafile_path('configure_nic.sh'),
                    remote_tmp_dir=args.remote_tmp_dir)
        cmd = ("sudo {}/configure_nic.sh "
               "--subnet_network {} --subnet_netmask {} --cloud {} --tmp_dir {}").format(
            args.remote_tmp_dir, subnet_network, subnet_netmask, self.name, args.remote_tmp_dir)
        rc, stdout, stderr = remote_exec_command(extra_vars, cmd)
        if rc:
            raise YBOpsRecoverableError(
                "Could not configure second nic {} {}".format(stdout, stderr))
        # Reboot instance
        remote_exec_command(extra_vars, 'sudo reboot')
        host_port_user = get_host_port_user(extra_vars)
        # Since this is on start, wait for server port to open.
        self.wait_for_server_ports(
            host_port_user["host"], args.search_pattern, server_ports)
        # Make sure we can connect into the node after the reboot as well.
        if wait_for_server(extra_vars, num_retries=120):
            pass
        else:
            raise YBOpsRecoverableError(
                "Could not connect to node {}".format(', '.join(server_ports)))

        # Verify that the command ran successfully:
        rc, stdout, stderr = remote_exec_command(extra_vars,
                                                 'ls {}/dhclient-script-*'
                                                 .format(args.remote_tmp_dir))
        if rc:
            raise YBOpsRecoverableError(
                "Second nic not configured at start up")

    # Compare certificate content and return
    # 0 -> if cert1 equals to cert2
    # 1 -> if cert1 is subset of cert2
    # 2 -> if cert2 is subset of cert1
    # 3 -> if none of the above satisfies

    def compare_certs(self, cert1, cert2):
        # Extract certificate values list from the string
        cert1_re = re.findall(
            "-----BEGIN.*?-----([\\s\\S]*?)-----END.*?-----", cert1, re.M)
        cert2_re = re.findall(
            "-----BEGIN.*?-----([\\s\\S]*?)-----END.*?-----", cert2, re.M)
        # Trim spaces and newlines and form a set
        cert1_set = \
            {"".join(y.strip() for y in x.splitlines()) for x in cert1_re}
        cert2_set = \
            {"".join(y.strip() for y in x.splitlines()) for x in cert2_re}

        if cert1_set == cert2_set:
            return 0
        if cert1_set < cert2_set:
            return 1
        if cert1_set > cert2_set:
            return 2

        return 3

    def get_cert_fingerprints(self, remote_shell, remote_cert_path):
        serials = []
        # This command returns 'SHA1 Fingerprint=<value>' separated by new lines.
        cmd = "bash -c \"while openssl x509 -fingerprint -noout 2>/dev/null;do :;done < '{}'\""
        output = remote_shell.check_exec_command(cmd.format(remote_cert_path))
        for line in output.splitlines():
            tokens = line.split('=')
            if len(tokens) == 2:
                logging.info("[app] Found fingerprint {} for {}"
                             .format(tokens[1], remote_cert_path))
                serials.append(tokens[1])
        return set(serials)

    def append_new_root_cert(self, connect_options, root_cert_path,
                             certs_location, certs_dir):
        remote_shell = RemoteShell(connect_options)
        yb_root_cert_path = os.path.join(certs_dir, self.ROOT_CERT_NAME)
        yb_root_cert_new_path = os.path.join(certs_dir, self.ROOT_CERT_NEW_NAME)
        # Give write permissions to cert directory
        remote_shell.check_exec_command('chmod -f 666 {}/* || true'.format(certs_dir))
        # Delete the new destination cert file if it exists.
        remote_shell.check_exec_command("rm -f '{}'".format(yb_root_cert_new_path))
        # Copy the new root cert to ca_new.crt
        if certs_location == self.CERT_LOCATION_NODE:
            remote_shell.check_exec_command("cp '{}' '{}'".format(root_cert_path,
                                                                  yb_root_cert_new_path))
        if certs_location == self.CERT_LOCATION_PLATFORM:
            remote_shell.put_file(root_cert_path, yb_root_cert_new_path)
        # Get the fingerprints of the certs.
        new_fingerprints = self.get_cert_fingerprints(remote_shell, yb_root_cert_new_path)
        current_fingerprints = self.get_cert_fingerprints(remote_shell, yb_root_cert_path)
        if not new_fingerprints.issubset(current_fingerprints):
            # Append new cert content to ca.crt.
            remote_shell.check_exec_command(
                "cat '{}' >> '{}'".format(yb_root_cert_new_path, yb_root_cert_path))
        else:
            logging.info("Multi cert is already created")
        # Reset the write permissions
        remote_shell.check_exec_command('chmod 400 {}/*'.format(certs_dir))

    def remove_old_root_cert(self, connect_options, certs_dir):
        remote_shell = RemoteShell(connect_options)
        yb_root_cert_path = os.path.join(certs_dir, self.ROOT_CERT_NAME)
        yb_root_cert_new_path = os.path.join(certs_dir, self.ROOT_CERT_NEW_NAME)
        # Check if ca_new.crt is present, it will be present if
        # APPEND_NEW_ROOT_CERT action was performed before
        file_verify = remote_shell.run_command_raw(
            "test -f '{}'".format(yb_root_cert_new_path))
        # No action needed if ca_new.crt is not present
        if not file_verify.exited:
            # Give write permissions to cert directory
            remote_shell.check_exec_command(
                'chmod -f 666 {}/* || true'.format(certs_dir))
            # Remove ca.crt and rename ca_new.crt to ca.crt
            remote_shell.check_exec_command("mv '{}' '{}'".format(
                yb_root_cert_new_path, yb_root_cert_path))
            # Reset the write permissions
            remote_shell.check_exec_command('chmod 400 {}/*'.format(certs_dir))

    def __verify_certs_hostname(self, node_crt_path, connect_options,
                                require_san_match=False, cmd_prefix=""):
        host_port_user = get_host_port_user(connect_options)
        host = host_port_user["host"]
        remote_shell = RemoteShell(connect_options)
        logging.info("Verifying Subject for certs {}".format(node_crt_path))

        # Get readable text version of cert
        cert_text = remote_shell.check_exec_command(
            "{}cat {}".format(cmd_prefix, node_crt_path)).encode('utf-8')
        # Extract commonName and subjectAltName from the cert text output
        cert = x509.load_pem_x509_certificate(cert_text)
        # Extract commonName (CN) and Subject Alternative Name (SAN) from the certificate
        cn_entry = cert.subject.get_attributes_for_oid(NameOID.COMMON_NAME)
        # Extract Subject Alternative Name (SAN) from the certificate
        san_entry = set()
        try:
            san = cert.extensions.get_extension_for_oid(
                ExtensionOID.SUBJECT_ALTERNATIVE_NAME).value
            # Extract only DNS names, IP addresses from the SAN extension
            san_entry_dns = san.get_values_for_type(x509.DNSName)
            if san_entry_dns:
                san_entry.update(("DNS", x) for x in san_entry_dns)
            san_entry_ip = san.get_values_for_type(x509.IPAddress)
            if san_entry_ip:
                san_entry.update(("IP Address", str(x)) for x in san_entry_ip)
        except x509.ExtensionNotFound:
            pass

        # Create cert object following the below dictionary format
        # https://docs.python.org/3/library/ssl.html#ssl.SSLSocket.getpeercert
        cert_cn = {'subject': ((('commonName', cn_entry[0].value if len(cn_entry) > 0 else ''),),)}
        cert_san = {'subjectAltName': tuple(san_entry)}

        # Check if the provided hostname matches with either CN or SAN
        cn_matched = _match_hostname(cert_cn, host)
        san_matched = _match_hostname(cert_san, host)

        if require_san_match and not san_matched:
            raise YBOpsRuntimeError(
                "'{}' does not match with any SAN entry of the node cert: {}, cert_san: {}. A"
                " matching SAN is required.".format(host, node_crt_path, cert_san))
        if not cn_matched and not san_matched:
            raise YBOpsRuntimeError(
                "'{}' does not match with any entry in CN or SAN of the node cert: {}, "
                "cert_cn: {}, cert_san: {}".format(host, node_crt_path, cert_cn, cert_san))

    def compute_certificate_fingerprint(self, connect_options, root_crt_path):
        try:
            remote_shell = RemoteShell(connect_options)
            cmd = "openssl x509 -in {} -fingerprint -noout -sha256".format(root_crt_path)
            out = remote_shell.run_command_raw(cmd)
            if out.exited != 0:
                # The root cert may be readable only by yugabyte, see verify_certs.
                out = remote_shell.run_command_raw("sudo -n -u yugabyte " + cmd)
            if out.exited != 0:
                raise YBOpsRuntimeError(out.stderr)
            out = out.stdout
            # Extract the fingerprint from the output
            match = re.search(r'Fingerprint=([A-F0-9:]+)', out)
            if not match:
                raise ValueError("Fingerprint not found in openssl output")
            return match.group(1)
        except Exception as e:
            logging.error("Error loading certificate: {}".format(e))
            raise YBOpsRuntimeError(
                "Failed to compute fingerprint for certificate at {}: {}".format(
                    root_crt_path, e))

    def verify_certs(self, root_crt_path, server_crt_path, server_key_path, connect_options,
                     verify_hostname=False, perform_extended_validation=False,
                     require_san_match=False):
        remote_shell = RemoteShell(connect_options)

        # Verify that the root cert, server certs and keys are not empty strings or None
        if not root_crt_path or not server_crt_path or not server_key_path:
            raise YBOpsRuntimeError(
                "Path to root cert: {}, server cert: {} or key: {} is empty."
                .format(root_crt_path, server_crt_path, server_key_path))

        # The configure step copies the certs as yugabyte (ConfigureInstancesMethod.get_ssh_user),
        # but this check connects as the provider's ssh user. The certs and the key only have to be
        # readable by yugabyte, so if the ssh user can't read them all, read them as yugabyte.
        paths = (root_crt_path, server_crt_path, server_key_path)
        prefix = ""
        if remote_shell.run_command_raw(
                "test -r {}".format(" -a -r ".join(paths))).exited != 0:
            prefix = "sudo -n -u yugabyte "

        # Verify that both cert and the key are present in FS and have read rights
        for name, path in (("Root cert", root_crt_path), ("Server cert", server_crt_path),
                           ("Key file", server_key_path)):
            file_verify = remote_shell.run_command_raw("{}test -r {}".format(prefix, path))
            if file_verify.exited != 0:
                raise YBOpsRuntimeError(
                    "{}: {} is absent or is not readable. {}".format(
                        name, path, file_verify.stderr).strip())

        # Verify OpenSSL is installed
        try:
            remote_shell.check_exec_command('which openssl')
        except YBOpsRuntimeError:
            logging.debug("Openssl not found, skipping certificate verification.")
            return

        # Verify if root and node certs are valid
        cert_verify = remote_shell.run_command_raw(
            ("{}openssl crl2pkcs7 -nocrl -certfile {} -certfile {} "
                "| openssl pkcs7 -print_certs -text -noout")
            .format(prefix, root_crt_path, server_crt_path))
        if cert_verify.exited == 1:
            raise YBOpsRuntimeError(
                "Provided certs ({}, {}) are not valid."
                .format(root_crt_path, server_crt_path))

        # Verify if the server cert is not expired
        validity_verify = remote_shell.run_command_raw(
            "{}openssl x509 -noout -checkend 86400 -in {}".format(prefix, server_crt_path))
        if validity_verify.exited == 1:
            raise YBOpsRuntimeError(
                "Node cert: {} is expired or will expire in one day.".format(server_crt_path))

        # Verify if node cert has valid signature and the certificate chain is valid
        signature_verify = remote_shell.run_command_raw(
            "{}openssl verify -CAfile {} {} | egrep error".format(
                prefix, root_crt_path, server_crt_path))
        if signature_verify.exited != 1:
            raise YBOpsRuntimeError(
                "Node cert: {} is not signed by the provided root cert: {}.".format(server_crt_path,
                                                                                    root_crt_path))
        if perform_extended_validation:
            # Verify both certificates are RSA
            for crt_path, cert_name in [(root_crt_path, "Root"), (server_crt_path, "Server")]:
                output = remote_shell.run_command_raw(
                    f"{prefix}openssl x509 -in {crt_path} -noout -text "
                    "| grep -i 'Signature Algorithm'")
                if output.exited != 0:
                    raise YBOpsRuntimeError(
                        f"Failed to read {cert_name.lower()} certificate - {crt_path}.")
                if "rsa" not in output.stdout.lower():
                    raise YBOpsRuntimeError(
                        f"{cert_name} certificate - {crt_path} is not using RSA algorithm.")

            # Verify server key is RSA and at least 2048 bits
            key_info = remote_shell.run_command_raw(
                f"{prefix}openssl rsa -in {server_key_path} -noout -text")
            if key_info.exited != 0:
                raise YBOpsRuntimeError(f"Key file: {server_key_path} is not using RSA algorithm.")

            # Extract and verify the key size
            key_size = int(key_info.stdout.split("Private-Key: (")[1].split()[0].strip())
            logging.info(f"Key size: {key_size}")
            if key_size < 2048:
                raise YBOpsRuntimeError(
                    f"RSA key size in server cert at {server_key_path} is less than 2048 bits.")

            # Verify key signs the certificate. This only compares the two moduli. They are
            # compared as printed, without piping them into a digest, so that a failed openssl
            # command is not hidden by the exit code of the command after the pipe.
            cert_result = remote_shell.run_command_raw(
                "{}openssl x509 -noout -modulus -in {}".format(prefix, server_crt_path))
            key_result = remote_shell.run_command_raw(
                "{}openssl rsa -noout -modulus -in {}".format(prefix, server_key_path))
            # Checked before comparing: run_command_raw does not raise, and a failed command
            # leaves stdout empty on both sides, so an unchecked comparison would read as a match
            # and pass a cert/key pair nothing had actually verified.
            for path, result in ((server_crt_path, cert_result), (server_key_path, key_result)):
                if result.exited != 0:
                    raise YBOpsRuntimeError(
                        "Could not read the modulus of {}: {}".format(path, result.stderr))
            if not cert_result.stdout.strip() or cert_result.stdout != key_result.stdout:
                raise YBOpsRuntimeError(
                    "Server certificate and server key do not match.")

        if verify_hostname:
            self.__verify_certs_hostname(server_crt_path, connect_options,
                                         require_san_match, prefix)

    def copy_server_certs(
            self,
            connect_options,
            root_cert_path,
            server_cert_path,
            server_key_path,
            certs_location,
            certs_dir,
            rotate_certs,
            skip_cert_validation):
        host_port_user = get_host_port_user(connect_options)
        remote_shell = RemoteShell(connect_options)
        node_ip = host_port_user["host"]
        cert_file = 'node.{}.crt'.format(node_ip)
        key_file = 'node.{}.key'.format(node_ip)
        yb_root_cert_path = os.path.join(certs_dir, self.ROOT_CERT_NAME)
        yb_server_cert_path = os.path.join(certs_dir, cert_file)
        yb_server_key_path = os.path.join(certs_dir, key_file)

        copy_root = True
        if rotate_certs:
            root_cert_command = remote_shell.run_command_raw(
                "cat '{}'".format(yb_root_cert_path))
            # In case of tls toggle root cert might not be present
            if not root_cert_command.exited:
                root_cert = root_cert_command.stdout
                root_cert_new = None
                if certs_location == self.CERT_LOCATION_NODE:
                    root_cert_new = remote_shell.check_exec_command(
                        "cat '{}'".format(root_cert_path))
                if certs_location == self.CERT_LOCATION_PLATFORM:
                    with open(root_cert_path) as file:
                        root_cert_new = file.read()
                if root_cert is not None and root_cert_new is not None:
                    compare_result = self.compare_certs(root_cert_new, root_cert)
                    if compare_result == 0 or compare_result == 1:
                        # Don't copy root certs if the new root cert is
                        # same or subset of the existing root cert
                        copy_root = False
                else:
                    raise YBOpsRuntimeError(
                        "Unable to fetch the certificate {}".format(root_cert_path))

        logging.info("Moving server certs located at {}, {}, {}.".format(
            root_cert_path, server_cert_path, server_key_path))

        remote_shell.check_exec_command('mkdir -p ' + certs_dir)
        # Give write permissions. If the command fails, ignore.
        remote_shell.check_exec_command('chmod -f 666 {}/* || true'.format(certs_dir))

        if certs_location == self.CERT_LOCATION_NODE:
            if skip_cert_validation == 'ALL':
                logging.info("Skipping all validations for certs for node {}".format(node_ip))
            else:
                verify_hostname = True
                if skip_cert_validation == 'HOSTNAME':
                    logging.info(
                        "Skipping host name validation for certs for node {}".format(node_ip))
                    verify_hostname = False
                self.verify_certs(root_cert_path, server_cert_path, server_key_path,
                                  connect_options, verify_hostname,
                                  require_san_match=skip_cert_validation == 'REQUIRE_SAN')
            if copy_root:
                remote_shell.check_exec_command("cp '{}' '{}'".format(root_cert_path,
                                                                      yb_root_cert_path))
            remote_shell.check_exec_command("cp '{}' '{}'".format(server_cert_path,
                                                                  yb_server_cert_path))
            remote_shell.check_exec_command("cp '{}' '{}'".format(server_key_path,
                                                                  yb_server_key_path))
        if certs_location == self.CERT_LOCATION_PLATFORM:
            if copy_root:
                remote_shell.put_file(root_cert_path, yb_root_cert_path)
            remote_shell.put_file(server_cert_path, yb_server_cert_path)
            remote_shell.put_file(server_key_path, yb_server_key_path)

        # Reset the write permission as a sanity check.
        remote_shell.check_exec_command('chmod 400 {}/*'.format(certs_dir))

    def copy_xcluster_root_cert(
            self,
            connect_options,
            root_cert_path,
            replication_config_name,
            xcluster_dest_certs_dir):
        host_port_user = get_host_port_user(connect_options)
        remote_shell = RemoteShell(connect_options)
        node_ip = host_port_user["host"]
        xcluster_root_cert_dir_path = os.path.join(xcluster_dest_certs_dir, replication_config_name)
        xcluster_root_cert_path = os.path.join(xcluster_root_cert_dir_path, self.ROOT_CERT_NAME)
        logging.info("Moving server cert located at {} to {}:{}.".format(
            root_cert_path, node_ip, xcluster_root_cert_dir_path))

        remote_shell.check_exec_command('mkdir -p ' + xcluster_root_cert_dir_path)
        # Give write permissions. If the command fails, ignore.
        remote_shell.check_exec_command('chmod -f 666 {}/* || true'.format(
            xcluster_root_cert_dir_path))
        remote_shell.put_file(root_cert_path, xcluster_root_cert_path)

        # Reset the write permission as a sanity check.
        remote_shell.check_exec_command('chmod 400 {}/*'.format(xcluster_root_cert_dir_path))

    def remove_xcluster_root_cert(
            self,
            connect_options,
            replication_config_name,
            xcluster_dest_certs_dir):
        def check_rm_result(rm_result):
            if rm_result.exited and rm_result.stderr.find("No such file or directory") == -1:
                raise YBOpsRuntimeError(
                    "Remote shell command 'rm' failed with "
                    "return code '{}' and error '{}'".format(rm_result.stderr.encode('utf-8'),
                                                             rm_result.exited))

        host_port_user = get_host_port_user(connect_options)
        remote_shell = RemoteShell(connect_options)
        node_ip = host_port_user["host"]
        xcluster_root_cert_dir_path = os.path.join(xcluster_dest_certs_dir, replication_config_name)
        xcluster_root_cert_path = os.path.join(xcluster_root_cert_dir_path, self.ROOT_CERT_NAME)
        logging.info("Removing server cert located at {} from server {}.".format(
            xcluster_root_cert_dir_path, node_ip))

        remote_shell.check_exec_command('chmod -f 666 {}/* || true'.format(
            xcluster_root_cert_dir_path))
        result = remote_shell.run_command_raw('rm ' + xcluster_root_cert_path)
        check_rm_result(result)
        # Remove the directory only if it is empty.
        result = remote_shell.run_command_raw('rm -d ' + xcluster_root_cert_dir_path)
        check_rm_result(result)
        # No need to check the result of this command.
        remote_shell.run_command_raw('rm -d ' + xcluster_dest_certs_dir)

    def cleanup_client_certs(self, connect_options):
        remote_shell = RemoteShell(connect_options)
        yb_root_cert_path = os.path.join(
            self.YSQLSH_CERT_DIR, self.CLIENT_ROOT_NAME)
        yb_client_cert_path = os.path.join(
            self.YSQLSH_CERT_DIR, self.CLIENT_CERT_NAME)
        yb_client_key_path = os.path.join(
            self.YSQLSH_CERT_DIR, self.CLIENT_KEY_NAME)

        logging.info("Removing client certs located at {}, {}, {}.".format(
            yb_root_cert_path, yb_client_cert_path, yb_client_key_path))

        # Give write permissions. If the command fails, ignore.
        remote_shell.check_exec_command(
            'chmod -f 666 {}/* || true'.format(self.YSQLSH_CERT_DIR))
        # Remove client certs
        remote_shell.check_exec_command(
            "rm '{}' '{}' '{}' || true".format(
                yb_root_cert_path, yb_client_cert_path, yb_client_key_path))
        # Reset the write permission as a sanity check.
        remote_shell.check_exec_command(
            'chmod 400 {}/* || true'.format(self.YSQLSH_CERT_DIR))

    def create_encryption_at_rest_file(self, extra_vars, connect_options):
        encryption_key_path = extra_vars["encryption_key_file"]  # Source file path
        key_node_dir = extra_vars["encryption_key_dir"]  # Target file path
        with open(encryption_key_path, "r") as f:
            encryption_key = f.read()
        key_file = os.path.basename(encryption_key_path)
        with tempfile.TemporaryDirectory() as common_path:
            # Write encryption-at-rest key to file
            with open(os.path.join(common_path, key_file), 'wb') as key_out:
                key_out.write(encryption_key)
            # Copy files over to node
            remote_shell = RemoteShell(connect_options)
            remote_shell.check_exec_command('mkdir -p ' + key_node_dir)
            remote_shell.put_file(os.path.join(common_path, key_file),
                                  os.path.join(key_node_dir, key_file))

    def get_host_info(self, args, get_all=False):
        """Use this to override in subclasses to use cloud-specific APIs to search the cloud
        instances for something that matches the given arguments.

        This method only returns one single entry that matches the search pattern, to be used
        internally by all code paths that require data about a certain instance.

        Args:
            args: the parsed command-line arguments, as setup by the relevant ArgParse instance.
        """
        return None

    def get_device_names(self, args):
        return []

    def get_mount_points_csv(self, args):
        if args.mount_points:
            return args.mount_points
        else:
            return ",".join(["{}{}".format(AbstractCloud.MOUNT_PATH_PREFIX, i)
                             for i in range(args.num_volumes)])

    def expand_file_system(self, args, connect_options):
        remote_shell = RemoteShell(connect_options)
        mount_points = self.get_mount_points_csv(args).split(',')
        for mount_point in mount_points:
            logging.info("Expanding file system with mount point: {}".format(mount_point))
            remote_shell.check_exec_command('sudo xfs_growfs {}'.format(mount_point))

    @staticmethod
    def _wait_for_disk_size_command(device_name, size_gb, rescan_script):
        """Shell command that runs rescan_script until the guest kernel sees size_gb GiB on the
        device, and fails if it does not within DISK_RESIZE_TIMEOUT_SEC.

        The rescan is repeated because the new size may not have reached the guest yet. Without
        this, xfs_growfs can run against the old size and succeed without growing anything.
        """
        # /sys/class/block/<dev>/size is always in 512-byte sectors.
        wait_script = (
            "want={sectors}; "
            "for i in $(seq {timeout}); do "
            "{rescan}; "
            "[ \"$(cat /sys/class/block/{dev}/size)\" -ge \"$want\" ] && exit 0; "
            "sleep 1; done; "
            "echo \"/dev/{dev} has $(cat /sys/class/block/{dev}/size) sectors, expected at least "
            "$want ({gb} GiB) after {timeout}s\" >&2; exit 1"
        ).format(sectors=size_gb * 1024 * 1024 * 2,
                 timeout=AbstractCloud.DISK_RESIZE_TIMEOUT_SEC,
                 rescan=rescan_script, dev=device_name, gb=size_gb)
        return "sudo bash -c '{}'".format(wait_script)

    def _rescan_and_expand_file_system(self, args, connect_options, device_pattern,
                                       rescan_command):
        """Grows the file systems of resized disks whose new size the guest sees only after a
        rescan. rescan_command(device_name, size_gb) is the command that waits for that size;
        device_pattern is the regex of the device names it supports.
        """
        remote_shell = RemoteShell(connect_options)
        mount_points = self.get_mount_points_csv(args).split(',')
        for mount_point in mount_points:
            quoted_mount_point = shlex.quote(mount_point)
            source = remote_shell.check_exec_command(
                "findmnt -rn -M {} -o SOURCE".format(quoted_mount_point)).strip()
            if not source:
                raise YBOpsRuntimeError(
                    "Could not find a mounted device for {}".format(mount_point))
            device_path = remote_shell.check_exec_command(
                "readlink -f -- {}".format(shlex.quote(source))).strip()
            device_name = os.path.basename(device_path)
            if not re.fullmatch(device_pattern, device_name):
                raise YBOpsRuntimeError(
                    "Unsupported data disk {} for mount point {}".format(
                        device_path, mount_point))

            remote_shell.check_exec_command(rescan_command(device_name, args.volume_size))
            logging.info("Expanding file system with mount point: {}".format(mount_point))
            remote_shell.check_exec_command('sudo xfs_growfs {}'.format(quoted_mount_point))

    def wait_for_server_ports(self, private_ip, instance_name, server_ports):
        sock = None
        retry_count = 0

        while retry_count < self.SERVER_RETRY_COUNT:
            logging.info("[app] Waiting for server ports: {}:{}".format(
                         private_ip, str(server_ports)))
            # Sleep just as a precaution
            time.sleep(self.SERVER_WAIT_SECONDS)
            # Try connecting with the given server ports in succession.
            for server_port in server_ports:
                server_port = int(server_port)
                logging.info("[app] Attempting socket connection to server port: {}:{}".format(
                             private_ip, str(server_port)))
                try:
                    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                    sock.settimeout(self.SERVER_TIMEOUT_SECONDS)
                    result = sock.connect_ex((private_ip, server_port))

                    if result == 0:
                        logging.info("[app] Connected to {}:{}".format(
                                     private_ip, str(server_port)))
                        return server_port
                finally:
                    if sock:
                        sock.close()
            # Increment retry only after attempts on all ports fail.
            retry_count += 1

        logging.error("[app] Start instance {} exceeded maxRetries!".format(instance_name))
        raise YBOpsRecoverableError(
            "Cannot reach the instance {} after its start at ports {}".format(
                instance_name, str(server_ports))
        )

    def wait_for_startup_script(self, args, connect_options):
        if self._wait_for_startup_script_command:
            rc, stdout, stderr = remote_exec_command(
                connect_options, self._wait_for_startup_script_command)
            if rc != 0:
                logging.error(
                    'Failed to wait for startup script completion on {}:'.format(
                        args.search_pattern))
                if stdout:
                    logging.error('STDOUT: {}'.format(stdout))
                if stderr:
                    logging.error('STDERR: {}'.format(stderr))
            return rc == 0

        return True

    def verify_startup_script(self, args, connect_options):
        cmd = "cat /etc/yb-boot-script-complete"
        rc, stdout, stderr = remote_exec_command(connect_options, cmd)
        if rc != 0:
            raise YBOpsRecoverableError(
                'Failed to read /etc/yb-boot-script-complete {}\nSTDOUT: {}\nSTDERR: {}\n'.format(
                    args.search_pattern, stdout, stderr))
        if stdout and stdout.strip(os.linesep) != args.boot_script_token:
            raise YBOpsRuntimeError(
                '/etc/yb-boot-script-complete on {} has incorrect token {}'.format(
                    args.search_pattern, stdout))

    def get_console_output(self, args):
        return ''

    def reboot_instance(self, args, server_ports):
        pass

    def hard_reboot_instance(self, args, server_ports):
        pass

    def normalize_instance_state(self, instance_state):
        """Map the cloud specific instance state to the generic normalized instance state.
        """
        return InstanceState.UNKNOWN

    def update_user_data(self, args):
        pass
