# Copyright (c) YugabyteDB, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
# in compliance with the License.  You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software distributed under the License
# is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
# or implied.  See the License for the specific language governing permissions and limitations
# under the License.

"""
What kind of machine this process runs on, as key=value fields for one line of a test log:

    machine_type=n2d-standard-16 cpu="AMD EPYC 7B13" cores=16 mem_gb=63

machine_type is the cloud's own name for the machine, asked of the cloud's instance metadata
server; it is empty where no such server answers. The other fields come from the operating system.
How long a test takes depends on the machine, and a host name does not say what the machine is.
"""

import functools
import logging
import os
import platform
import re
import subprocess
import urllib.error
import urllib.request

from typing import Any, Dict, Optional, Tuple

from yugabyte.common_util import is_macos

# Most clouds serve instance metadata at this link-local address, GCP and AWS among them; only the
# paths and the required headers differ from cloud to cloud. It is used rather than GCP's host name
# for it so that no DNS lookup, which a socket timeout does not bound, is made on a machine that is
# in neither cloud.
METADATA_BASE_URL = 'http://169.254.169.254'
GCP_MACHINE_TYPE_PATH = '/computeMetadata/v1/instance/machine-type'
AWS_TOKEN_PATH = '/latest/api/token'
AWS_INSTANCE_TYPE_PATH = '/latest/meta-data/instance-type'

# The server is on the machine's own link, so an answer takes milliseconds or does not come.
METADATA_TIMEOUT_SEC = 1.0
OS_COMMAND_TIMEOUT_SEC = 5.0

# A machine type as the clouds spell them (n2d-standard-16, c7g.4xlarge). Whatever else answers at
# the metadata address is not one.
MACHINE_TYPE_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$')


class NoRedirectHandler(urllib.request.HTTPRedirectHandler):
    """
    Refuses every redirect, which then surfaces as the HTTP error it is. Neither cloud's server
    redirects these requests, and a redirect to a host name would bring a DNS lookup back.
    """

    def redirect_request(self, *args: Any, **kwargs: Any) -> None:
        return None


def metadata_request(
        path: str, headers: Dict[str, str], method: str = 'GET') -> Tuple[bool, Optional[str]]:
    """
    Asks the instance metadata server for path. Returns whether a server answered at all, and the
    body of a successful answer (None otherwise). Never raises.
    """
    request = urllib.request.Request(METADATA_BASE_URL + path, headers=headers, method=method)
    # The address is link-local: a proxy from the environment cannot reach it.
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), NoRedirectHandler())
    try:
        with opener.open(request, timeout=METADATA_TIMEOUT_SEC) as response:
            return True, response.read(4096).decode('utf-8', errors='replace').strip()
    except urllib.error.HTTPError:
        return True, None
    except Exception:
        return False, None


def valid_machine_type(text: Optional[str]) -> str:
    return text if text and MACHINE_TYPE_RE.match(text) else ''


def cloud_machine_type() -> str:
    """The cloud's name for this machine's type, or an empty string outside GCP and AWS."""
    answered, text = metadata_request(GCP_MACHINE_TYPE_PATH, {'Metadata-Flavor': 'Google'})
    if text:
        # GCP answers projects/<project number>/machineTypes/<machine type>.
        return valid_machine_type(text.rsplit('/', 1)[-1])
    if not answered:
        # Nothing serves the address, so the AWS request below would only wait as long again.
        return ''
    _, token = metadata_request(
        AWS_TOKEN_PATH, {'X-aws-ec2-metadata-token-ttl-seconds': '60'}, method='PUT')
    if not token:
        return ''
    _, text = metadata_request(AWS_INSTANCE_TYPE_PATH, {'X-aws-ec2-metadata-token': token})
    return valid_machine_type(text)


def command_output(args: Tuple[str, ...]) -> str:
    """The stripped standard output of a command, or an empty string when it cannot be run."""
    try:
        return subprocess.run(
            args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, universal_newlines=True,
            timeout=OS_COMMAND_TIMEOUT_SEC, check=True).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ''


def labeled_value(text: str, label: str) -> str:
    """The value of the first '<label> : <value>' line of text, or an empty string."""
    for line in text.splitlines():
        name, separator, value = line.partition(':')
        if separator and name.strip().lower() == label:
            return value.strip()
    return ''


def linux_cpu_model() -> str:
    # x86 names the model in /proc/cpuinfo. aarch64 gives only numeric ids there, which lscpu
    # turns into a name.
    try:
        with open('/proc/cpuinfo') as cpuinfo_file:
            model = labeled_value(cpuinfo_file.read(), 'model name')
    except OSError:
        model = ''
    return model or labeled_value(command_output(('lscpu',)), 'model name')


def cpu_model() -> str:
    if is_macos():
        model = command_output(('sysctl', '-n', 'machdep.cpu.brand_string'))
    else:
        model = linux_cpu_model()
    # The architecture is the least that can be said of a CPU whose model cannot be read.
    return model or platform.machine()


def memory_gb() -> Optional[int]:
    """Physical memory in GiB, rounded, or None when it cannot be read."""
    try:
        if is_macos():
            total_bytes = int(command_output(('sysctl', '-n', 'hw.memsize')))
        else:
            total_bytes = os.sysconf('SC_PAGE_SIZE') * os.sysconf('SC_PHYS_PAGES')
    except (OSError, ValueError):
        return None
    return round(total_bytes / 2 ** 30) if total_bytes > 0 else None


def format_shape(machine_type: str, cpu: str, cores: Optional[int], mem_gb: Optional[int]) -> str:
    """The fields in their fixed order. A field whose value is not known keeps its key."""
    cpu = re.sub(r'\s+', ' ', cpu.replace('"', '')).strip()
    return 'machine_type=%s cpu="%s" cores=%s mem_gb=%s' % (
        machine_type, cpu, cores or '', mem_gb or '')


@functools.lru_cache(maxsize=None)
def get_worker_shape() -> str:
    """
    The shape of this machine, worked out once per process: a machine does not change shape while
    it is up. Returns an empty string, and never raises, when it cannot be worked out, so that
    whatever is about to run on the machine still runs.
    """
    try:
        return format_shape(cloud_machine_type(), cpu_model(), os.cpu_count(), memory_gb())
    except Exception:
        logging.exception("Could not work out the shape of this machine")
        return ''
