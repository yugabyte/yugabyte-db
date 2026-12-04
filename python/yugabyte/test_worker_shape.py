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
Unit tests for worker_shape.py. The cloud metadata servers are played by an HTTP server on the
loopback interface, so no test depends on where it runs; the fields read from the operating
system are read for real, on whichever platform runs the tests.
"""

import http.server
import re
import socket
import threading

from typing import Any, Iterator, List, Tuple

import pytest

from yugabyte import worker_shape

AWS_TOKEN = 'token-for-test'
REDIRECT_TARGET_PATH = '/redirect-target'


class FakeMetadataHandler(http.server.BaseHTTPRequestHandler):
    """Answers as the server's cloud ('gcp' or 'aws') does, and records the requests it gets."""

    def answer(self, status: int, body: str = '', location: str = '') -> None:
        self.send_response(status)
        self.send_header('Content-Length', str(len(body)))
        if location:
            self.send_header('Location', location)
        self.end_headers()
        self.wfile.write(body.encode())

    def handle_request(self) -> None:
        server: Any = self.server
        server.requests.append((self.command, self.path))
        gcp_path = worker_shape.GCP_MACHINE_TYPE_PATH
        if server.cloud == 'redirecting':
            if self.path == REDIRECT_TARGET_PATH:
                return self.answer(200, 'n2d-standard-16')
            return self.answer(302, location=REDIRECT_TARGET_PATH)
        if server.cloud == 'gcp' and (self.command, self.path) == ('GET', gcp_path):
            if self.headers.get('Metadata-Flavor') != 'Google':
                return self.answer(403)
            return self.answer(200, 'projects/123456789/machineTypes/n2d-standard-16\n')
        if server.cloud == 'aws' and (self.command, self.path) == (
                'PUT', worker_shape.AWS_TOKEN_PATH):
            if not self.headers.get('X-aws-ec2-metadata-token-ttl-seconds'):
                return self.answer(400)
            return self.answer(200, AWS_TOKEN)
        if server.cloud == 'aws' and (self.command, self.path) == (
                'GET', worker_shape.AWS_INSTANCE_TYPE_PATH):
            if self.headers.get('X-aws-ec2-metadata-token') != AWS_TOKEN:
                return self.answer(401)
            return self.answer(200, server.aws_instance_type)
        return self.answer(404)

    do_GET = handle_request
    do_PUT = handle_request

    def log_message(self, format: str, *args: Any) -> None:
        pass


@pytest.fixture
def fake_metadata_server(monkeypatch: pytest.MonkeyPatch) -> Iterator[Any]:
    server: Any = http.server.HTTPServer(('127.0.0.1', 0), FakeMetadataHandler)
    server.cloud = 'gcp'
    server.aws_instance_type = 'c7g.4xlarge'
    server.requests = []
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    monkeypatch.setattr(
        worker_shape, 'METADATA_BASE_URL', 'http://127.0.0.1:%d' % server.server_address[1])
    # A proxy must not be asked for the metadata address.
    monkeypatch.setenv('http_proxy', 'http://127.0.0.1:1')
    try:
        yield server
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


def requests_of(server: Any) -> List[Tuple[str, str]]:
    return list(server.requests)


def test_the_machine_type_on_gcp(fake_metadata_server: Any) -> None:
    assert worker_shape.cloud_machine_type() == 'n2d-standard-16'
    assert requests_of(fake_metadata_server) == [('GET', worker_shape.GCP_MACHINE_TYPE_PATH)]


def test_the_machine_type_on_aws(fake_metadata_server: Any) -> None:
    fake_metadata_server.cloud = 'aws'
    assert worker_shape.cloud_machine_type() == 'c7g.4xlarge'
    assert requests_of(fake_metadata_server) == [
        ('GET', worker_shape.GCP_MACHINE_TYPE_PATH),
        ('PUT', worker_shape.AWS_TOKEN_PATH),
        ('GET', worker_shape.AWS_INSTANCE_TYPE_PATH)]


def test_an_answer_that_is_no_machine_type_is_dropped(fake_metadata_server: Any) -> None:
    fake_metadata_server.cloud = 'aws'
    fake_metadata_server.aws_instance_type = '<html>not a machine type</html>'
    assert worker_shape.cloud_machine_type() == ''


def test_a_server_of_neither_cloud_gives_no_machine_type(fake_metadata_server: Any) -> None:
    fake_metadata_server.cloud = 'neither'
    assert worker_shape.cloud_machine_type() == ''


def test_a_redirect_is_not_followed(fake_metadata_server: Any) -> None:
    fake_metadata_server.cloud = 'redirecting'
    assert worker_shape.cloud_machine_type() == ''
    assert ('GET', REDIRECT_TARGET_PATH) not in requests_of(fake_metadata_server)
    assert ('PUT', REDIRECT_TARGET_PATH) not in requests_of(fake_metadata_server)


def test_no_server_is_asked_once(monkeypatch: pytest.MonkeyPatch) -> None:
    # A port that was just free: connecting to it is refused.
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        closed_port = probe.getsockname()[1]
    monkeypatch.setattr(
        worker_shape, 'METADATA_BASE_URL', 'http://127.0.0.1:%d' % closed_port)
    calls = []
    real_request = worker_shape.metadata_request

    def counting_request(*args: Any, **kwargs: Any) -> Any:
        calls.append(args[0])
        return real_request(*args, **kwargs)

    monkeypatch.setattr(worker_shape, 'metadata_request', counting_request)
    assert worker_shape.cloud_machine_type() == ''
    assert calls == [worker_shape.GCP_MACHINE_TYPE_PATH]


def test_the_format() -> None:
    assert worker_shape.format_shape('n2d-standard-16', 'AMD EPYC 7B13', 16, 63) == \
        'machine_type=n2d-standard-16 cpu="AMD EPYC 7B13" cores=16 mem_gb=63'
    # An unknown value leaves its key in place, and the CPU's name cannot break the quoting.
    assert worker_shape.format_shape('', ' Some  "CPU"\tname ', None, None) == \
        'machine_type= cpu="Some CPU name" cores= mem_gb='


def test_the_operating_system_fields_on_this_host() -> None:
    assert worker_shape.cpu_model()
    memory_gb = worker_shape.memory_gb()
    assert memory_gb is not None and memory_gb >= 1


def test_the_shape_of_this_host(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(worker_shape, 'cloud_machine_type', lambda: 'n2d-standard-16')
    worker_shape.get_worker_shape.cache_clear()
    try:
        shape = worker_shape.get_worker_shape()
        assert re.match(
            r'^machine_type=n2d-standard-16 cpu="[^"]+" cores=[1-9][0-9]* mem_gb=[1-9][0-9]*$',
            shape), shape

        # Worked out once per process.
        monkeypatch.setattr(worker_shape, 'cloud_machine_type', lambda: 'another-type')
        assert worker_shape.get_worker_shape() == shape
    finally:
        worker_shape.get_worker_shape.cache_clear()


def test_a_failure_gives_an_empty_shape(monkeypatch: pytest.MonkeyPatch) -> None:
    def fail() -> str:
        raise RuntimeError('for the test')

    monkeypatch.setattr(worker_shape, 'cloud_machine_type', lambda: '')
    monkeypatch.setattr(worker_shape, 'cpu_model', fail)
    worker_shape.get_worker_shape.cache_clear()
    try:
        assert worker_shape.get_worker_shape() == ''
    finally:
        worker_shape.get_worker_shape.cache_clear()
