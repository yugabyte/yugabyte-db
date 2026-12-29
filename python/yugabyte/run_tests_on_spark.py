#!/usr/bin/env python3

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
#

"""
Run YugaByte tests on Spark using PySpark.

Example (mostly useful during testing this script):

cd ~/code/yugabyte

Run all C++ tests:

"$SPARK_INSTALLATION_DIR/bin/spark-submit" \
    python/yugabyte/run_tests_on_spark.py \
    --spark-master-url=spark://$SPARK_HOST:$SPARK_PORT \
    --build-root "$PWD/build/release-gcc-dynamic-ninja" \
    --verbose \
    --reports-dir /tmp \
    --write_report \
    --save_report_to_build_dir \
    --cpp \
    --recreate_archive_for_workers

Run Java tests satisfying a particular regex:

"$SPARK_INSTALLATION_DIR/bin/spark-submit" \
    python/yugabyte/run_tests_on_spark.py \
    --spark-master-url=spark://$SPARK_HOST:$SPARK_PORT \
    --build-root "$PWD/build/release-gcc-dynamic-ninja" \
    --verbose \
    --reports-dir=/tmp \
    --write_report \
    --save_report_to_build_dir \
    --java \
    --test_filter_re=org[.]yb[.].*Pg.* \
    --send_archive_to_workers \
    --recreate_archive_for_workers
"""

import argparse
import contextlib
import email.utils
import errno
import functools
import getpass
import glob
import gzip
import json
import logging
import math
import operator
import os
import platform
import pwd
import random
import re
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import traceback

from dataclasses import asdict as dataclasses_asdict
from datetime import datetime

from collections import defaultdict

from typing import List, Dict, Iterator, Set, Tuple, Optional, Any, cast

sys.path.append(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from yugabyte import csi_report  # noqa
from yugabyte import file_util  # noqa
from yugabyte import build_paths  # noqa
from yugabyte.test_descriptor import TEST_DESCRIPTOR_SEPARATOR  # noqa

# An upper bound on a single test's running time. In practice there are multiple other timeouts
# that should be triggered earlier.
TEST_TIMEOUT_UPPER_BOUND_SEC = 35 * 60

# Default for maximum test failure threshold, after which the Spark job will be aborted
DEFAULT_MAX_NUM_TEST_FAILURES = 200

# Default for test artifact size limit to copy back to the build host, in bytes.
MAX_ARTIFACT_SIZE_BYTES = 100 * 1024 * 1024


def wait_for_path_to_exist(target_path: str) -> None:
    if os.path.exists(target_path):
        return
    waited_for_sec = 0
    start_time_sec = time.time()
    printed_msg_at_sec: float = 0.0
    MSG_PRINT_INTERVAL_SEC = 5.0
    TIMEOUT_SEC = 120
    while not os.path.exists(target_path):
        current_time_sec = time.time()
        if current_time_sec - printed_msg_at_sec >= MSG_PRINT_INTERVAL_SEC:
            sys.stderr.write("Path '%s' does not exist, waiting\n" % target_path)
            printed_msg_at_sec = current_time_sec
        if current_time_sec - start_time_sec >= TIMEOUT_SEC:
            raise IOError(
                "Timed out after %.1f seconds waiting for path to exist: %s" % (
                    current_time_sec - start_time_sec, target_path
                ))
        time.sleep(0.1)
    elapsed_time = time.time() - start_time_sec
    sys.stderr.write("Waited for %.1f seconds for the path '%s' to appear\n" % (
        elapsed_time, target_path
    ))


sys.path.append(os.path.join(os.path.dirname(__file__), '..', 'python'))
from yugabyte import yb_dist_tests  # noqa
from yugabyte import command_util  # noqa
from yugabyte.common_util import (  # noqa
    set_to_comma_sep_str,
    is_macos,
)
from yugabyte import artifact_upload  # noqa
from yugabyte import worker_shape  # noqa

REPEAT_FAILURE_LIMIT = 50

# Most new tests per build the --new_test_repetitions pass will repeat, mirroring
# REPEAT_FAILURE_LIMIT above: one source change can create hundreds of new test names (a
# parameterized instantiation, a renamed test binary), and repeating all of them would cost more
# than the lane they ride on. Past the limit a sample of this size is repeated.
NEW_TEST_LIMIT = 50

# Least share of this build's tests the known-test list (--known_test_list) has to cover for it to
# be used as the baseline for "new". This is not a cap on how many tests are repeated
# (NEW_TEST_LIMIT is): a list short of it is not used at all. The pipeline writes the list from
# the previous launch of the lane; one that ended early reported a fraction of its tests, and every
# test it never reached would otherwise read as new.
NEW_TEST_MIN_KNOWN_RATIO = 0.9

# Least share of a job's tests that must have an expected run time for the job to be packed
# (--pack_target_sec, see plan_spark_tasks). A durations file that covers less than this was most
# likely written from another lane's launch or from one that ended early, and the times it does
# have are then not to be trusted either.
PACK_MIN_KNOWN_RATIO = 0.9

# The largest job, in test attempts, that is packed (see plan_spark_tasks). A job this small is
# what packing is for: with one test per task it asks for an executor per test, and each sets up a
# build tree to run a handful of them. A larger job keeps every executor it gets busy for long, so
# one test per task wastes little there, and it is where a lost executor would cost a packed job
# the most.
PACK_MAX_TESTS = 1000

# How many tasks, running and waiting, the cluster scaling daemon counts per node when it sizes a
# Linux Spark cluster, where a node has one core (see plan_spark_tasks).
SCALING_DAEMON_TASKS_PER_NODE = 25

# How long to wait for the Spark master's status page when asking who holds the cluster's cores.
SPARK_MASTER_UI_TIMEOUT_SEC = 10

# The whole Spark application can be lost to autoscaled worker churn, e.g. while workers are
# scaling in (symptom: "Master removed our application: FAILED"). Submit the job for the
# not-yet-completed test attempts up to SPARK_JOB_MAX_SUBMITS times, re-creating the Spark context
# if needed.
SPARK_JOB_MAX_SUBMITS = 3
# When the failed tests also run on the baseline, concurrently with the diff re-runs (see
# rerun_failed_tests_on_diff_and_baseline), the diff job is submitted this many seconds before the
# baseline job so Spark's FIFO scheduler registers it first and gives its tasks priority. A short
# head start is enough; the baseline job is best-effort and only backfills idle cores.
BASELINE_SUBMIT_ORDER_DELAY_SEC = 10

# Special Jenkins environment variables. They are propagated to tasks running in a distributed way
# on Spark.
JENKINS_ENV_VARS = [
    "BUILD_TYPE",
    "BUILD_ID",
    "BUILD_NUMBER",
    "BUILD_TAG",
    "BUILD_URL",
    "CVS_BRANCH",
    "CSI_SERVER",
    "CSI_PROJ",
    "CSI_TOKEN",
    "EXECUTOR_NUMBER",
    "GIT_BRANCH",
    "GIT_COMMIT",
    "GIT_URL",
    "GITHUB_TOKEN",
    "JAVA_HOME",
    "JENKINS_URL",
    "JOB_NAME",
    "NODE_NAME",
    "SVN_REVISION",
    "WORKSPACE",
    ]

# In addition, all variables with names starting with the following prefix are propagated.
PROPAGATED_ENV_VAR_PREFIX = 'YB_'

SPARK_URLS = {
    'linux_default': os.getenv(
        'YB_LINUX_PY3_SPARK_URL',
        'spark://spark-for-yugabyte-linux-default.example.com:7077'),
    'linux_asan_tsan': os.getenv(
        'YB_ASAN_TSAN_PY3_SPARK_URL',
        'spark://spark-for-yugabyte-linux-asan-tsan.example.com:7077'),
    'macos': os.getenv(
        'YB_MACOS_PY3_SPARK_URL',
        'spark://spark-for-yugabyte-macos.example.com:7077'),
}

# This has to match what we output in run-test.sh if YB_LIST_CTEST_TESTS_ONLY is set.
CTEST_TEST_PROGRAM_RE = re.compile(r'^.* ctest test: \"(.*)\"$')

# Non-gtest tests and tests with internal dependencies that we should run in one shot. This almost
# duplicates a from common-test-env.sh, but that is probably OK since we should not be adding new
# such tests.
ONE_SHOT_TESTS = set([
        'c_test',
        'db_sanity_test'])

HASH_COMMENT_RE = re.compile('#.*$')

THREAD_JOIN_TIMEOUT_SEC = 10

ARCHIVE_SHA_FILE_NAME = 'extracted_from_archive.sha256'

# An archive already in object storage (GCS or S3) is reused only while younger than this. The
# bucket has to keep an object for longer than this plus the longest run: a worker downloads the
# archive at its first task on that tree, for the baseline tree hours into the run, and fails its
# tasks if a lifecycle rule has deleted the object by then.
ARCHIVE_STORAGE_MAX_REUSE_AGE_SEC = 24 * 3600
GCP_METADATA_TOKEN_URL = (
    'http://metadata.google.internal/computeMetadata/v1/instance/service-accounts/default/token')
ARCHIVE_DOWNLOAD_ATTEMPTS = 3
ARCHIVE_DOWNLOAD_CHUNK_BYTES = 8 * 1024 * 1024
# How long one attempt of the aws CLI to copy the archive from S3 may take. All the attempts
# together stay inside ARCHIVE_LOCK_WAIT_SEC, which is how long the other tasks of a worker wait
# for the one that downloads, with a few minutes to spare for the extraction that follows under
# the same hold of the lock.
S3_DOWNLOAD_TIMEOUT_SEC = 5 * 60

# The format of the baseline build record this understands (see make_baseline_conf_from_record).
BASELINE_RECORD_FORMAT = 1
# The worker archive of a baseline build is used only while younger than this. The bucket deletes it
# at 3 days, and workers download it during the re-run phase, which this leaves 4 hours for.
BASELINE_ARCHIVE_MAX_AGE_SEC = (3 * 24 - 4) * 3600
# How long to wait for the cloud CLI to read or describe one small object.
STORAGE_READ_TIMEOUT_SEC = 120
# What the gcloud and aws CLIs print when the object to read is not there. Anything else, such as
# access denied, says nothing about whether it is.
STORAGE_NOT_FOUND_MESSAGES = ('matched no objects', 'not found: 404', '(404)', '(NoSuchKey)')

# How many times Spark gets to run a task whose worker cannot set up or run a build that is checked
# there (TestConfig.check_build_runs) before the task gives up on its tests and reports them as not
# run. Each retry is a chance of another worker. Has to stay below spark.task.maxFailures (4 by
# default), at which Spark fails the whole job.
UNRUNNABLE_BUILD_MAX_TASK_ATTEMPTS = 3
BUILD_CHECK_TIMEOUT_SEC = 30
# How long a worker may take to install the thirdparty of a build that is checked there. The check
# runs before the timer that ends a test that takes too long.
THIRDPARTY_INSTALL_TIMEOUT_SEC = 10 * 60
# How long an install that is stopped gets to remove what it has downloaded so far.
THIRDPARTY_INSTALL_CLEANUP_SEC = 30

# The untar script's first command: it waits for the lock on fd 200, which the script opens on the
# lock file. A caller that already holds that lock (hold_archive_lock) puts the no-op in its place.
UNTAR_SCRIPT_TAKE_LOCK_CMD = 'flock -w 180 200 || exit 5'
UNTAR_SCRIPT_LOCK_HELD_CMD = ': # the caller holds the lock'
# How long a task waits in hold_archive_lock: for another task's download and extraction, where the
# untar script's own wait only has an extraction to sit out.
ARCHIVE_LOCK_WAIT_SEC = 20 * 60
ARCHIVE_LOCK_POLL_SEC = 0.2
# Files the untar script leaves next to itself for its caller (initialize_remote_task), named by
# these suffixes on the script's path: the first one's modification time is when the script held
# the lock, and the second exists if the script extracted the archive.
UNTAR_SCRIPT_LOCK_HELD_SUFFIX = '.lock_held'
UNTAR_SCRIPT_EXTRACTED_SUFFIX = '.extracted'

UNTAR_SCRIPT_TEMPLATE = """#!{bash_shebang}
set -euo pipefail
(
    PATH=/usr/local/bin:$PATH
    {take_lock}
    : >'{untar_script_path}{lock_held_suffix}'
    # Check existing workspace.
    if [[ -d '{remote_yb_src_root}' ]]; then
        previous_sha256_file_path='{remote_yb_src_root}/{archive_sha_file_name}'
        if [[ ! -f $previous_sha256_file_path ]]; then
            echo "File $previous_sha256_file_path does not exist!" >&2
            previous_sha256sum="None-Found"
        else
            previous_sha256sum=$(<"$previous_sha256_file_path")
        fi
        if [[ $previous_sha256sum == '{expected_archive_sha256sum}' ]]; then
            echo "Found existing archive installation at '{remote_yb_src_root}' with correct" \
                 "expected checksum '$previous_sha256sum'."
        else
            echo "Removing '{remote_yb_src_root}': it was installed from archive with checksum" \
                 "'$previous_sha256sum' but we are installing one with checksum" \
                 "'{expected_archive_sha256sum}'."
            rm -rf '{remote_yb_src_root}'
        fi
    fi
    if [[ ! -d '{remote_yb_src_root}' ]]; then
        : >'{untar_script_path}{extracted_suffix}'
        if [[ ! -f '{untar_script_path_for_reference}' ]]; then
            cp '{untar_script_path}' '{untar_script_path_for_reference}'
        fi
        actual_archive_sha256sum=$( (
            [[ $OSTYPE == linux* ]] && sha256sum '{archive_path}' ||
            shasum --algorithm 256 '{archive_path}'
        ) | awk '{{ print $1 }}' )
        if [[ $actual_archive_sha256sum != '{expected_archive_sha256sum}' ]]; then
          echo "Archive SHA256 sum of '{archive_path}' is $actual_archive_sha256sum, which" \
               "does not match expected value: {expected_archive_sha256sum}." >&2
          exit 1
        fi
        chmod 0755 '{untar_script_path_for_reference}'
        yb_src_root_extract_tmp_dir='{remote_yb_src_root}'.$RANDOM.$RANDOM.$RANDOM.$RANDOM
        # Remove any left over temp directories
        rm -rf '{remote_yb_src_root}'.*.*.*.*
        mkdir -p "$yb_src_root_extract_tmp_dir"
        if [[ -x /bin/pigz ]]; then
            # Decompress faster with pigz
            /bin/pigz -dc '{archive_path}' | tar xf - -C "$yb_src_root_extract_tmp_dir"
        else
            tar xzf '{archive_path}' -C "$yb_src_root_extract_tmp_dir"
        fi
        echo '{expected_archive_sha256sum}' \
                >"$yb_src_root_extract_tmp_dir/{archive_sha_file_name}"
        mv "$yb_src_root_extract_tmp_dir" '{remote_yb_src_root}'
    fi
)  200>'{lock_path}'
"""

# Global variables. Some of these are used on the remote worker side.
verbose = False
g_spark_master_url_override = None
propagated_env_vars: Dict[str, str] = {}
spark_context = None
# Copy of the details list init_spark_context() was called with, so an equivalent context can be
# re-created if the Spark application is lost mid-run (e.g. to Spark worker autoscaling).
g_spark_context_details: List[str] = []
# Every worker archive distributed to the current context, for the same reason: addFile is per
# SparkContext, so a re-created one has to be given the whole set again. There is more than one when
# the failed tests also run on the baseline (see prepare_baseline_conf_and_archive).
g_spark_archives: List[str] = []
archive_sha256sum = None
g_max_num_test_failures = sys.maxsize
# Job groups whose Spark job was explicitly cancelled (because the number of test failures reached
# the limit)
g_cancelled_job_groups: Set[str] = set()
# Packing several tests into one Spark task (see plan_spark_tasks). The target is the expected run
# time a task should hold, in seconds; 0 turns packing off.
g_pack_target_sec: float = 0
# Expected run time of a test in seconds, by its descriptor without the attempt index. Loaded from
# --test_durations_file, then set for every test of the main pass to the time it took there.
g_expected_test_time_sec: Dict[str, float] = {}
# The Spark master's web UI, e.g. http://host:8080, which says how many cores the cluster has.
g_spark_master_ui_url: Optional[str] = None


# Name of the job group each Spark job runs in, so when some jobs share Spark context we can:
# 1. Cancel job individually.
# 2. Distinguish their output in logs.
ALL_TESTS_ON_DIFF_JOB_GROUP = 'all-tests-on-diff'
FAILED_TESTS_ON_DIFF_JOB_GROUP = 'failed-tests-on-diff'
FAILED_TESTS_ON_BASELINE_JOB_GROUP = 'failed-tests-on-baseline'
# The extra runs of the tests new to this lane (--new_test_repetitions), after the main pass.
NEW_TESTS_ON_DIFF_JOB_GROUP = 'new-tests-on-diff'


def configure_logging() -> None:
    log_level = logging.INFO
    logging.basicConfig(
        level=log_level,
        format="[%(filename)s:%(lineno)d] %(asctime)s %(levelname)s: %(message)s")


def delete_if_exists_log_errors(file_path: str) -> None:
    if os.path.exists(file_path):
        try:
            if os.path.isdir(file_path):
                subprocess.check_call(['rm', '-rf', file_path])
            else:
                os.remove(file_path)
        except OSError as os_error:
            logging.error("Error deleting file %s: %s", file_path, os_error)


def log_heading(msg: str) -> None:
    logging.info('\n%s\n%s\n%s' % ('-' * 80, msg, '-' * 80))


# Initializes the spark context. The details list will be incorporated in the Spark application
# name visible in the Spark web UI.
def init_spark_context(conf: yb_dist_tests.TestConfig,
                       details: List[str] = []) -> None:
    global spark_context
    global g_spark_context_details
    if spark_context:
        return
    # Save a copy before this function appends to details, so restart_spark_context() can pass an
    # equivalent list here again.
    g_spark_context_details = list(details)
    log_heading("Initializing Spark context")
    build_type = conf.build_type
    from pyspark import SparkContext  # type: ignore

    spark_master_url = g_spark_master_url_override
    if spark_master_url is None:
        if is_macos():
            logging.info("This is macOS, using the macOS Spark cluster")
            spark_master_url = SPARK_URLS['macos']
        elif build_type in ['asan', 'asan_release', 'tsan', 'tsan_release', 'tsan_slow']:
            logging.info("Using a separate Spark cluster for ASAN and TSAN tests")
            spark_master_url = SPARK_URLS['linux_asan_tsan']
        else:
            logging.info("Using the regular Spark cluster for non-ASAN/TSAN tests")
            spark_master_url = SPARK_URLS['linux_default']

    logging.info("Spark master URL: %s", spark_master_url)
    spark_master_url = os.environ.get('YB_SPARK_MASTER_URL', spark_master_url)
    details += [
        'user: {}'.format(getpass.getuser()),
        'build type: {}'.format(build_type)
        ]

    if 'Version' in os.environ and 'YB_RELEASE_BUILD_NUMBER' in os.environ:
        details.append('version: {}-b{}'.format(os.environ['Version'],
                                                os.environ['YB_RELEASE_BUILD_NUMBER']))
    if 'BUILD_URL' in os.environ:
        details.append('URL: {}'.format(os.environ['BUILD_URL']))

    spark_context = SparkContext(spark_master_url, "YB tests: {}".format(' '.join(details)))
    for module_name in ['yb', 'yugabyte']:
        yb_python_zip_path = yb_dist_tests.get_tmp_filename(
                prefix=f'{module_name}_python_module_for_spark_workers_',
                suffix='.zip', auto_remove=True)
        logging.info("Creating a zip archive with the '%s' python module at %s",
                     module_name, yb_python_zip_path)
        zip_cmd_args = [
            'zip', '--recurse-paths', '--quiet', yb_python_zip_path, module_name,
            '-x', '*.sw?', '-x', '*.pyc']
        subprocess.check_call(zip_cmd_args, cwd=os.path.join(conf.yb_src_root, 'python'))
        spark_context.addPyFile(yb_python_zip_path)
    if archive_sent_through_spark(conf):
        assert conf.archive_for_workers is not None
        remember_archive_for_workers(conf.archive_for_workers)
    # Send every remembered archive, not just this conf's. A re-created context starts with nothing
    # distributed, and the baseline tree's archive went to the context this one replaces -
    # without replaying it, its tasks fail with "Archive not found" on the new context, which is
    # exactly the lost-application recovery the failed-tests-on-baseline job lives inside.
    send_archives_to_workers()

    log_heading("Initialized Spark context")


def remember_archive_for_workers(archive_path: str) -> None:
    if archive_path not in g_spark_archives:
        g_spark_archives.append(archive_path)


# Whether conf's archive reaches the workers through Spark's addFile. An archive the driver
# published to object storage is not: Spark copies every added file to every executor before its
# first task, needed or not, so adding it as well would bring back the transfer that path avoids.
def archive_sent_through_spark(conf: yb_dist_tests.TestConfig) -> bool:
    return conf.archive_for_workers is not None and conf.archive_storage_url is None


def parse_storage_url(url: str) -> Tuple[str, str, str]:
    """The scheme ('gs' or 's3'), bucket and object name of an object storage URL."""
    scheme, separator, rest = url.partition('://')
    if not separator or scheme not in ('gs', 's3'):
        raise ValueError("Not a gs:// or s3:// URL: %s" % url)
    bucket, _, object_name = rest.partition('/')
    if not bucket or not object_name:
        raise ValueError("No bucket or object name in %s" % url)
    return scheme, bucket, object_name


def run_storage_read_cmd(cmd: List[str], url: str) -> Optional[str]:
    """
    The output of a cloud CLI command that reads or describes the object at url, or None if the
    object is not there. Raises IOError if that cannot be told.
    """
    try:
        result = subprocess.run(
            cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            encoding='utf-8', errors='replace', timeout=STORAGE_READ_TIMEOUT_SEC)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise IOError("Could not read %s: %s" % (url, error))
    if result.returncode == 0:
        return result.stdout
    message = result.stderr.strip()
    if any(not_found in message for not_found in STORAGE_NOT_FOUND_MESSAGES):
        return None
    raise IOError("Could not read %s: %s" % (url, message[-500:]))


def get_storage_object_age_sec(url: str) -> Optional[float]:
    """Age of the GCS or S3 object in seconds, or None if it is not there. Raises IOError if that
    cannot be told."""
    scheme, bucket, object_name = parse_storage_url(url)
    if scheme == 'gs':
        describe_cmd = ['gcloud', 'storage', 'objects', 'describe', url,
                        '--format=value(creation_time)']
    else:
        describe_cmd = ['aws', 's3api', 'head-object', '--bucket', bucket, '--key', object_name,
                        '--query', 'LastModified', '--output', 'text']
    output = run_storage_read_cmd(describe_cmd, url)
    if output is None:
        return None
    created = output.strip()
    try:
        created_at = datetime.fromisoformat(created.replace('Z', '+00:00'))
    except ValueError:
        try:
            # Version 1 of the aws CLI prints S3's own format: "Tue, 01 Dec 2026 17:46:34 GMT".
            created_at = email.utils.parsedate_to_datetime(created)
        except (TypeError, ValueError):
            raise IOError("Could not tell the age of %s from %r" % (url, created))
    return time.time() - created_at.timestamp()


def storage_object_age_sec(url: str) -> Optional[float]:
    """Age of the GCS or S3 object in seconds, or None if it is not there or cannot be described."""
    try:
        return get_storage_object_age_sec(url)
    except IOError as error:
        logging.warning("%s", error)
        return None


def storage_copy_cmd(source: str, destination: str) -> List[str]:
    """The cloud CLI command that copies between a local file and a gs:// or s3:// URL."""
    if source.startswith('gs://') or destination.startswith('gs://'):
        return ['gcloud', 'storage', 'cp', source, destination]
    return ['aws', 's3', 'cp', '--only-show-errors', source, destination]


def read_storage_object(url: str) -> Optional[str]:
    """
    The text of a small GCS or S3 object, or None if it is not there. Raises IOError if that cannot
    be told or the object cannot be read.
    """
    if parse_storage_url(url)[0] == 'gs':
        return run_storage_read_cmd(['gcloud', 'storage', 'cat', url], url)
    return run_storage_read_cmd(storage_copy_cmd(url, '-'), url)


def publish_archive_to_storage(conf: yb_dist_tests.TestConfig, prefix: Optional[str]) -> None:
    """
    Uploads conf's worker archive under the gs:// or s3:// prefix (--archive_storage_prefix), named
    by its checksum, and records its URL in conf.archive_storage_url, so that the workers download
    it from object storage instead of all fetching it from the driver through Spark's file server,
    where the driver's network link is the limit. Best-effort: without the prefix, on macOS, or if
    the upload fails, the URL stays unset and the archive goes through Spark as before. The caller
    passes a prefix in the cloud the Spark cluster runs in, GCS on GCP and S3 on AWS: a worker reads
    the object with its own VM's credentials, and nothing on a worker falls back to Spark.
    """
    prefix = (prefix or '').strip()
    if not prefix or is_macos() or not conf.archive_for_workers or not conf.archive_sha256sum:
        return
    if not prefix.startswith(('gs://', 's3://')):
        logging.warning("--archive_storage_prefix %s is not a gs:// or s3:// URL, sending the "
                        "archive through Spark", prefix)
        return
    url = '%s/%s.tar.gz' % (prefix.rstrip('/'), conf.archive_sha256sum)
    start_time_sec = time.time()
    try:
        age_sec = storage_object_age_sec(url)
        reused = age_sec is not None and age_sec < ARCHIVE_STORAGE_MAX_REUSE_AGE_SEC
        if not reused:
            subprocess.check_call(storage_copy_cmd(conf.archive_for_workers, url))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        logging.warning("Could not upload %s to %s, sending it through Spark instead: %s",
                        conf.archive_for_workers, url, error)
        return
    conf.archive_storage_url = url
    logging.info("Workers will download the archive from %s (%s, %.1f sec)", url,
                 'already there' if reused else 'uploaded', time.time() - start_time_sec)


# Writes everything stream has to path and returns the SHA256 sum of it.
def write_stream_and_hash(stream: Any, path: str) -> str:
    import hashlib

    sha256 = hashlib.sha256()
    with open(path, 'wb') as output_file:
        while True:
            chunk = stream.read(ARCHIVE_DOWNLOAD_CHUNK_BYTES)
            if not chunk:
                break
            sha256.update(chunk)
            output_file.write(chunk)
    return sha256.hexdigest()


# Runs on a Spark worker on GCP. Streams the object to tmp_path with the worker VM's own service
# account (from the GCP metadata server, so the worker needs no key file), hashing it on the way.
# Returns the SHA256 sum of what it wrote.
def fetch_gcs_object(gcs_url: str, tmp_path: str) -> str:
    import urllib.parse
    import urllib.request

    _, bucket, object_name = parse_storage_url(gcs_url)
    media_url = 'https://storage.googleapis.com/storage/v1/b/%s/o/%s?alt=media' % (
        urllib.parse.quote(bucket, safe=''), urllib.parse.quote(object_name, safe=''))
    token_request = urllib.request.Request(
        GCP_METADATA_TOKEN_URL, headers={'Metadata-Flavor': 'Google'})
    with urllib.request.urlopen(token_request, timeout=30) as token_response:
        access_token = json.load(token_response)['access_token']
    media_request = urllib.request.Request(
        media_url, headers={'Authorization': 'Bearer ' + access_token})
    with urllib.request.urlopen(media_request, timeout=300) as response:
        return write_stream_and_hash(response, tmp_path)


# Runs on a Spark worker on AWS. Has the aws CLI write the object to its standard output and copies
# that to tmp_path, hashing it on the way. The CLI signs the request with the credentials of the
# worker's instance role, so the worker needs no key file. Reading the CLI's output, instead of
# letting it write the file, leaves tmp_path as the only file on disk: the CLI downloads a file
# under a temporary name of its own, which a killed CLI leaves behind, and a CLI whose reader is
# gone stops instead of finishing a download nobody removes. A failure carries the CLI's own
# message, which says why (no such key, access denied): on the driver it is the only trace of what
# the worker saw. Returns the SHA256 sum of what it wrote.
def fetch_s3_object(s3_url: str, tmp_path: str) -> str:
    import tempfile

    timed_out = threading.Event()
    with tempfile.TemporaryFile() as stderr_file:
        with subprocess.Popen(storage_copy_cmd(s3_url, '-'), stdout=subprocess.PIPE,
                              stderr=stderr_file) as process:
            def kill_on_timeout() -> None:
                timed_out.set()
                process.kill()

            timer = threading.Timer(S3_DOWNLOAD_TIMEOUT_SEC, kill_on_timeout)
            timer.start()
            try:
                sha256sum = write_stream_and_hash(process.stdout, tmp_path)
                return_code = process.wait()
            finally:
                timer.cancel()
                # Only still running if the copy above failed. Does nothing after the wait.
                process.kill()
        # A CLI that exited with 0 finished its copy, even if the timer fired just after.
        if return_code != 0 and timed_out.is_set():
            raise IOError("aws s3 cp did not finish in %s sec" % S3_DOWNLOAD_TIMEOUT_SEC)
        if return_code != 0:
            stderr_file.seek(0)
            raise IOError("aws s3 cp exited with code %d: %s" % (
                return_code, stderr_file.read().decode('utf-8', 'replace').strip()[-500:]))
    return sha256sum


# Runs on a Spark worker. Downloads the GCS or S3 object next to dest_path and moves it into place
# only if its checksum matches. Retries a few times before giving up.
def download_archive_from_storage(url: str, dest_path: str, expected_sha256sum: str) -> None:
    fetch_object = fetch_gcs_object if parse_storage_url(url)[0] == 'gs' else fetch_s3_object
    last_error: Optional[Exception] = None
    for attempt in range(1, ARCHIVE_DOWNLOAD_ATTEMPTS + 1):
        tmp_path = '%s.download.%d' % (dest_path, random.randint(0, 2**32))
        start_time_sec = time.time()
        try:
            actual_sha256sum = fetch_object(url, tmp_path)
            if actual_sha256sum != expected_sha256sum:
                raise IOError("SHA256 sum of %s is %s, expected %s" % (
                    url, actual_sha256sum, expected_sha256sum))
            os.replace(tmp_path, dest_path)
            logging.info("Downloaded %s in %.1f sec", url, time.time() - start_time_sec)
            return
        except Exception as error:
            last_error = error
            logging.warning("Attempt %d of %d to download %s failed: %s",
                            attempt, ARCHIVE_DOWNLOAD_ATTEMPTS, url, error)
            if os.path.exists(tmp_path):
                os.remove(tmp_path)
            if attempt < ARCHIVE_DOWNLOAD_ATTEMPTS:
                time.sleep(5 * attempt)
    raise IOError("Could not download %s: %s" % (url, last_error))


# Runs on a Spark worker. Holds the untar script's lock (flock on the same file), waiting up to
# ARCHIVE_LOCK_WAIT_SEC for it, and yields the locked file descriptor: a child process given it
# (pass_fds) keeps the lock for as long as it runs, even if this process is killed first.
@contextlib.contextmanager
def hold_archive_lock(lock_path: str) -> Iterator[int]:
    import fcntl

    deadline_sec = time.time() + ARCHIVE_LOCK_WAIT_SEC
    with open(lock_path, 'a') as lock_file:
        while True:
            try:
                fcntl.flock(lock_file, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.time() >= deadline_sec:
                    raise IOError("Could not lock %s in %d sec" % (
                        lock_path, ARCHIVE_LOCK_WAIT_SEC))
                time.sleep(ARCHIVE_LOCK_POLL_SEC)
        try:
            yield lock_file.fileno()
        finally:
            fcntl.flock(lock_file, fcntl.LOCK_UN)


# Runs on a Spark worker, before the untar script and under the same hold of its lock (the caller's
# hold_archive_lock), so no other task can change the tree or download in between. Downloads conf's
# archive from object storage to archive_path, unless the tree extracted from it is already in
# place (the untar script then skips extraction and never reads the archive) or the archive is
# already there. Returns whether it downloaded.
def fetch_archive_from_storage_if_needed(
        conf: yb_dist_tests.TestConfig, archive_path: str) -> bool:
    assert conf.archive_storage_url is not None and conf.archive_sha256sum is not None
    sha_file_path = os.path.join(conf.yb_src_root, ARCHIVE_SHA_FILE_NAME)
    if os.path.isfile(sha_file_path):
        with open(sha_file_path) as sha_file:
            if sha_file.read().strip() == conf.archive_sha256sum:
                return False
    if os.path.exists(archive_path):
        return False
    download_archive_from_storage(conf.archive_storage_url, archive_path, conf.archive_sha256sum)
    return True


# Distributes every remembered archive to the current context. Called on each context creation, so a
# context re-created after a lost application carries the same archives as the one it replaces.
def send_archives_to_workers() -> None:
    assert spark_context is not None
    for archive_path in g_spark_archives:
        logging.info("Will send the archive %s to all Spark workers", archive_path)
        spark_context.addFile(archive_path)  # type: ignore


def spark_context_is_stopped() -> bool:
    if spark_context is None:
        return True
    # SparkContext.stop() clears _jsc, so a context that was stopped through this process is already
    # known to be stopped.
    if spark_context._jsc is None:
        return True
    try:
        return cast(bool, spark_context._jsc.sc().isStopped())
    except Exception:
        logging.exception("Could not check if the Spark context is stopped, assuming it is")
        return True


# py4j is only importable once pyspark has been set up (pyspark puts it on sys.path), and it is
# absent entirely in the unit-test environment, so we resolve it lazily and cache the result. When
# py4j cannot be imported this is an empty tuple and unit-tests fall back to
# spark_context_is_stopped().
@functools.lru_cache(maxsize=1)
def spark_bridge_error_types() -> Tuple[type, ...]:
    try:
        from py4j.protocol import Py4JError  # type: ignore
        return (Py4JError,)
    except ImportError:
        return ()


# Stop and re-create the Spark context after the application was lost, e.g. when the standalone
# master removed it due to executor failures on autoscaled workers that were shutting down.
def restart_spark_context(conf: yb_dist_tests.TestConfig) -> None:
    global spark_context
    log_heading("Re-creating the Spark context")
    if spark_context is not None:
        try:
            spark_context.stop()
        except Exception:
            logging.exception("Error stopping the old Spark context, creating a new one anyway")
        spark_context = None
    init_spark_context(conf, list(g_spark_context_details))


def get_bash_path() -> str:
    candidates = []
    if sys.platform == 'darwin':
        # Try to use Homebrew bash on macOS.
        arch = platform.machine()
        if arch == 'arm64':
            candidates.append('/opt/homebrew/bin/bash')
        else:
            candidates.append('/usr/local/bin/bash')
    candidates.append('/bin/bash')  # This exists on both macOS and RHEL.
    candidates.append('/usr/bin/bash')
    for candidate in candidates:
        if os.path.exists(candidate):
            return candidate
    raise ValueError("Could not find Bash in any of the following locations: %s" % candidates)


def copy_to_host(artifact_paths: List[str], dest_host: str) -> artifact_upload.FileTransferResult:

    # A function to transform source paths to destination paths.
    def path_transformer(artifact_path: str) -> str:
        if is_macos():
            return get_mac_shared_nfs(artifact_path)
        else:
            return yb_dist_tests.to_real_nfs_path(artifact_path)

    return artifact_upload.copy_artifacts_to_host(
        artifact_paths=artifact_paths,
        dest_host=dest_host,
        method=artifact_upload.UploadMethod.from_env(),
        max_file_size=MAX_ARTIFACT_SIZE_BYTES,
        path_transformer=path_transformer)


def upload_spark_stderr(
        conf: yb_dist_tests.TestConfig,
        test_descriptor_str: str,
        csi_id: str) -> None:
    from pyspark import SparkFiles  # type: ignore
    spark_stderr_src = os.path.join(os.path.abspath(SparkFiles.getRootDirectory()), 'stderr')

    test_descriptor = yb_dist_tests.TestDescriptor(test_descriptor_str)
    error_output_path = join_build_root_with(conf, test_descriptor.rel_error_output_path)
    spark_stderr_dest = error_output_path.replace('__error.log', '__spark_stderr.log')

    error_log_dir_path = os.path.dirname(spark_stderr_dest)
    file_util.mkdir_p(error_log_dir_path)

    logging.info(f"Copying spark stderr {spark_stderr_src} to {spark_stderr_dest}")
    shutil.copyfile(spark_stderr_src, spark_stderr_dest)
    csi_report.upload_log(csi_id, time.time(), [spark_stderr_dest])


def copy_spark_stderr(
        conf: yb_dist_tests.TestConfig,
        test_descriptor_str: str,
        csi_id: str,
        build_host: str) -> artifact_upload.FileTransferResult:
    """
    If the initialization or the test fails, copy the Spark worker stderr log back to build host.
    :param test_descriptor_str: Test descriptor to figure out the correct name for the log file.
    :param build_host: Host to which the log will be copied.
    :return: None
    """
    if conf.recorded_files is not None:
        # The build host has no copy of this tree to put the log into.
        return artifact_upload.FileTransferResult()
    try:
        from pyspark import SparkFiles  # type: ignore
        spark_stderr_src = os.path.join(os.path.abspath(SparkFiles.getRootDirectory()), 'stderr')

        test_descriptor = yb_dist_tests.TestDescriptor(test_descriptor_str)
        error_output_path = join_build_root_with(conf, test_descriptor.rel_error_output_path)
        spark_stderr_dest = error_output_path.replace('__error.log', '__spark_stderr.log')

        error_log_dir_path = os.path.dirname(spark_stderr_dest)
        file_util.mkdir_p(error_log_dir_path)

        logging.info(f"Copying spark stderr {spark_stderr_src} to {spark_stderr_dest}")
        shutil.copyfile(spark_stderr_src, spark_stderr_dest)
        csi_report.upload_log(csi_id, time.time(), [spark_stderr_dest])
        return copy_to_host(
            artifact_paths=[spark_stderr_dest],
            dest_host=build_host)

    except Exception as e:
        logging.exception("Error copying spark stderr log")
        result = artifact_upload.FileTransferResult()
        result.exception_traceback = traceback.format_exc()
        return result


def join_build_root_with(conf: yb_dist_tests.TestConfig, rel_path: str) -> str:
    return os.path.join(conf.build_root, rel_path)


# Stops process, started in a session of its own, with everything it started. They get grace_sec to
# exit by themselves.
def stop_process_group(process: Any, grace_sec: float) -> None:
    with contextlib.suppress(ProcessLookupError):
        os.killpg(process.pid, signal.SIGTERM)
        deadline_sec = time.time() + grace_sec
        while time.time() < deadline_sec:
            # Reaps the process itself. The group can outlive it: a shell ends at once.
            process.poll()
            os.killpg(process.pid, 0)
            time.sleep(0.1)
        os.killpg(process.pid, signal.SIGKILL)
    process.wait()


# Installs the thirdparty of conf's build where YB_THIRDPARTY_DIR says, unless it is there. Needs
# BUILD_ROOT in the environment: on a worker set_env_on_spark_worker sets it for every task.
def install_thirdparty_if_missing(
        conf: yb_dist_tests.TestConfig, timeout_sec: Optional[float] = None) -> None:
    if os.path.isdir(os.environ.get('YB_THIRDPARTY_DIR', '')):
        return
    cmd = [os.path.join(conf.yb_src_root, 'build-support', 'find_or_download_thirdparty.sh')]
    # In a session of its own, so that all it started can be killed with it. The download runs below
    # it and holds the lock that every other install of this thirdparty on the host waits for.
    process = subprocess.Popen(cmd, start_new_session=True)
    try:
        return_code = process.wait(timeout=timeout_sec)
    except BaseException:
        # download_and_extract_archive.py uses the time to remove its temporary directory, which
        # nothing else does.
        stop_process_group(process, THIRDPARTY_INSTALL_CLEANUP_SEC)
        raise
    if return_code != 0:
        raise subprocess.CalledProcessError(return_code, cmd)


# Runs on a Spark worker, once conf's tree is in place. Raises if the build does not run here.
#
# Runs bin/run-with-timeout, the binary every C++ test is launched through. It is linked against
# yb_util, so loading it exercises the tree's library resolution at this path. That takes the
# build's own thirdparty, so install it first: run-test.sh would only do that after this check.
def check_build_runs_here(conf: yb_dist_tests.TestConfig) -> None:
    install_thirdparty_if_missing(conf, THIRDPARTY_INSTALL_TIMEOUT_SEC)
    subprocess.check_call(
        [os.path.join(conf.build_root, 'bin', 'run-with-timeout'), str(BUILD_CHECK_TIMEOUT_SEC),
         'true'],
        timeout=BUILD_CHECK_TIMEOUT_SEC * 2)


class BuildUnrunnable(Exception):
    """A worker could not set up or run the build of its task, on the last attempt that it gets."""
    def __init__(self, cause: Exception) -> None:
        super().__init__(str(cause))
        # Only a command that ran has an exit code: 1 stands for all else. A negative one is the
        # signal that ended it, which a shell shows as 128 + signal.
        exit_code = getattr(cause, 'returncode', None) or 1
        self.exit_code = 128 - exit_code if exit_code < 0 else exit_code


# This is executed on a Spark executor.
def parallel_run_test(test_descriptor_str: str, fail_count: Any, test_results: Any,
                      rerun: bool,
                      conf: yb_dist_tests.TestConfig,
                      env_vars: Dict[str, str],
                      job_log_prefix: str) -> None:
    """
    Runs one test attempt inside a Spark task: run_tests_job calls this for each test attempt of a
    task (one, unless the job is packed - see plan_spark_tasks), Spark runs as many tasks
    concurrently as the cluster has cores, and this is where a test is actually executed.

    conf is the submitting job's tree config, unpickled from the task closure, so it is this
    task's own copy rather than module state a previous task on this worker happened to leave
    behind. env_vars carries the same job's CSI launch (see run_tests_job).
    """
    from pyspark import TaskContext  # type: ignore
    attempt = TaskContext.get().attemptNumber()

    worker_uptime_sec = read_uptime_sec()
    try:
        setup_times = initialize_remote_task(conf, env_vars)
        if conf.check_build_runs:
            check_start_sec = time.time()
            check_build_runs_here(conf)
            setup_times.build_check_sec = time.time() - check_start_sec
    except Exception as e:
        if conf.check_build_runs and attempt + 1 >= UNRUNNABLE_BUILD_MAX_TASK_ATTEMPTS:
            raise BuildUnrunnable(e) from e
        build_host = os.environ.get('YB_BUILD_HOST', None)
        if build_host:
            copy_spark_stderr(conf, test_descriptor_str, '', build_host)
        raise e

    wait_for_path_to_exist(conf.build_root)

    # Created files/directories will be writable by the group.
    old_umask = os.umask(2)

    test_descriptor = yb_dist_tests.TestDescriptor(test_descriptor_str)

    # This task's launch, as initialize_remote_task just put it in the environment: the diff's for a
    # diff task, the baseline's for a baseline task.
    csi_launch = csi_report.env_launch()

    # This is saved in the test result file by process_test_result.py.
    os.environ['YB_TEST_DESCRIPTOR_STR'] = test_descriptor_str

    os.environ['YB_TEST_ATTEMPT_INDEX'] = str(test_descriptor.attempt_index)
    os.environ['build_type'] = conf.build_type
    os.environ['YB_RUNNING_TEST_ON_SPARK'] = '1'
    os.environ['BUILD_ROOT'] = conf.build_root
    # run-test.sh prints it in the test's log, under the line that names this host.
    os.environ['YB_TEST_WORKER_SHAPE'] = worker_shape.get_worker_shape()

    test_started_running_flag_file = yb_dist_tests.get_tmp_filename(
            prefix='yb_test_started_running_flag_file')

    os.environ['YB_TEST_STARTED_RUNNING_FLAG_FILE'] = test_started_running_flag_file

    error_output_path = join_build_root_with(conf, test_descriptor.rel_error_output_path)
    os.environ['YB_TEST_EXTRA_ERROR_LOG_PATH'] = error_output_path

    timestamp_str = datetime.now().strftime('%Y%m%d%H%M%S%f')
    random_part = ''.join([str(random.randint(0, 9)) for i in range(10)])
    test_tmp_dir = os.path.join(
            os.environ.get('YB_TEST_TMP_BASE_DIR', '/tmp'),
            f'yb_test.{test_descriptor.str_for_file_name()}.{timestamp_str}.{random_part}')
    os.environ['TEST_TMPDIR'] = test_tmp_dir

    artifact_list_path = yb_dist_tests.get_tmp_filename(
            prefix='yb_test_artifact_list', suffix='.txt')
    os.environ['YB_TEST_ARTIFACT_LIST_PATH'] = artifact_list_path
    logging.info("Setting YB_TEST_ARTIFACT_LIST_PATH to %s", artifact_list_path)

    timer_thread = None
    build_host = os.environ.get('YB_BUILD_HOST')
    assert build_host is not None

    try:
        start_time_sec = time.time()

        csi_id, failed_in_earlier_task_attempt = csi_report.create_test(
            test_descriptor, start_time_sec, attempt, rerun)
        if failed_in_earlier_task_attempt:
            logging.info(
                f"{job_log_prefix}Test {test_descriptor} failed in an earlier attempt of this "
                f"Spark task (this is attempt {attempt}); it counts as failed whatever it does now")

        error_log_dir_path = os.path.dirname(os.path.abspath(error_output_path))
        file_util.mkdir_p(error_log_dir_path)
        # For debugging purpose, we could send output to both test log and spark log, but
        # generally, timestamps should be enough to correlate any issues.
        #    'set -o pipefail; cd %s; "%s" %s 2>&1 | tee "%s"; exit ${PIPESTATUS[0]}' % (
        runner_oneline = \
            'cd %s; "%s" %s > "%s" 2>&1' % (
                shlex.quote(conf.build_root),
                conf.get_run_test_script_path(),
                test_descriptor.args_for_run_test,
                error_output_path
            )
        process = subprocess.Popen(
            [get_bash_path(), '-c', runner_oneline],
        )

        # Terminate extremely long running tests using a timer thread.
        def handle_timeout(csi_id: str, build_host: str, error_output_path: str) -> None:
            if process.poll() is None:
                final_time_sec = time.time()
                elapsed_time_sec = final_time_sec - start_time_sec
                logging.warning("Test %s is being terminated due to timeout after %.1f seconds",
                                test_descriptor, elapsed_time_sec)
                if csi_id:
                    csi_report.close_item(csi_id, final_time_sec, 'interrupted', [],
                                          launch=csi_launch)
                    csi_report.upload_log(csi_id, final_time_sec, [error_output_path])
                    upload_spark_stderr(conf, test_descriptor_str, csi_id)
                else:
                    if build_host:
                        copy_spark_stderr(conf, test_descriptor_str, csi_id, build_host)
                process.kill()

        timer_thread = threading.Timer(
            interval=TEST_TIMEOUT_UPPER_BOUND_SEC, function=handle_timeout,
            args=(csi_id, build_host, error_output_path))
        timer_thread.start()
        exit_code = process.wait()
        end_time_sec = time.time()
        elapsed_time_sec = end_time_sec - start_time_sec

        additional_log_message = ''
        if elapsed_time_sec > TEST_TIMEOUT_UPPER_BOUND_SEC:
            additional_log_message = '(ran longer than %d seconds)' % TEST_TIMEOUT_UPPER_BOUND_SEC

        elapsed_time_sec = time.time() - start_time_sec
        logging.info(
            f"{job_log_prefix}Test {test_descriptor} ran on {socket.gethostname()} in "
            f"{elapsed_time_sec:.2f} seconds, exit code: {exit_code}{additional_log_message}")
        csi_result = 'passed'
        if exit_code != 0:
            csi_result = 'failed'
        if exit_code != 0 or failed_in_earlier_task_attempt:
            # The count of the earlier attempt was dropped with the rest of its results.
            fail_count.add(1)

        artifact_copy_result: Optional[artifact_upload.FileTransferResult] = None
        spark_error_copy_result: Optional[artifact_upload.FileTransferResult] = None

        failed_without_output = False
        if os.path.isfile(error_output_path) and os.path.getsize(error_output_path) == 0:
            # Empty error output file (<something>__error.log).
            if exit_code == 0:
                # Test succeeded, no error output.
                os.remove(error_output_path)
            else:
                # The test failed, but there is no error output.
                failed_without_output = True

        artifact_paths = []
        csi_tags = []

        rel_artifact_paths = None
        if conf.archive_for_workers:
            artifact_paths = [error_output_path]
            if os.path.exists(artifact_list_path):
                with open(artifact_list_path) as artifact_list_file:
                    for artifact_path_pattern in artifact_list_file:
                        artifact_path_pattern = artifact_path_pattern.strip()
                        if not artifact_path_pattern:
                            continue
                        logging.info("Artifact pattern to copy to main build host: '%s'",
                                     artifact_path_pattern)
                        glob_result = glob.glob(os.path.abspath(artifact_path_pattern))
                        artifact_paths.extend(glob_result)
                        if not glob_result:
                            logging.warning("No artifacts found for pattern: '%s'",
                                            artifact_path_pattern)
                # Find a better way to identify skipped tests? This depends on
                # postprocess_test_result.py running successfully.
                testres_file = next((f for f in artifact_paths if 'test_report.json' in f), None)
                if testres_file:
                    with open(testres_file) as trf:
                        result_summary = json.load(trf)
                        if 'num_skipped' in result_summary and result_summary['num_skipped'] == 1:
                            csi_result = 'skipped'
                        if 'fail_tags' in result_summary:
                            csi_tags = result_summary['fail_tags']

                if csi_result in ['failed', 'skipped']:
                    csi_report.upload_log(csi_id, end_time_sec, artifact_paths)
            else:
                logging.warning("Artifact list does not exist: '%s'", artifact_list_path)

            # With recorded_files the build host has no copy of this tree to copy to.
            if not csi_id and conf.recorded_files is None:
                artifact_copy_result = copy_to_host(artifact_paths, build_host)
            if exit_code != 0:
                if not csi_id:
                    spark_error_copy_result = copy_spark_stderr(conf, test_descriptor_str, csi_id,
                                                                build_host)
                else:
                    upload_spark_stderr(conf, test_descriptor_str, csi_id)

            rel_artifact_paths = [
                os.path.relpath(os.path.abspath(artifact_path), conf.yb_src_root)
                for artifact_path in artifact_paths]

        csi_report.close_item(csi_id, end_time_sec, csi_result, csi_tags, launch=csi_launch)

        test_results.add(yb_dist_tests.TestResult(
            exit_code=exit_code,
            test_descriptor=test_descriptor,
            elapsed_time_sec=elapsed_time_sec,
            failed_without_output=failed_without_output,
            artifact_paths=rel_artifact_paths,
            artifact_copy_result=artifact_copy_result,
            spark_error_copy_result=spark_error_copy_result,
            skipped=csi_result == 'skipped',
            failed_in_earlier_task_attempt=failed_in_earlier_task_attempt,
            worker_host=socket.gethostname(),
            start_time_sec=start_time_sec,
            worker_uptime_sec=worker_uptime_sec,
            setup_times=setup_times))
        return None
    finally:
        delete_if_exists_log_errors(test_tmp_dir)
        delete_if_exists_log_errors(test_started_running_flag_file)
        delete_if_exists_log_errors(artifact_list_path)
        os.umask(old_umask)
        if timer_thread is not None:
            timer_thread.cancel()
            timer_thread.join(timeout=THREAD_JOIN_TIMEOUT_SEC)


def run_spark_task(test_descriptor_strs: List[str], fail_count: Any, test_results: Any,
                   rerun: bool,
                   conf: yb_dist_tests.TestConfig,
                   env_vars: Dict[str, str],
                   job_log_prefix: str) -> None:
    """
    Runs the test attempts of one Spark task in sequence on this executor: one attempt, or the
    several that plan_spark_tasks packed together.

    The results of a task reach the driver only when the whole task finishes. When an attempt
    raises or the executor is lost, Spark runs the whole task again, and the results of the
    attempts that had already finished are dropped with it: those tests run and report once more.
    What a test did before the loss is still in CSI, and a test that had failed stays a failed one
    (TestResult.failed_in_earlier_task_attempt).

    Once the build turns out not to run here (TestConfig.check_build_runs), the tests left are
    reported as not run, all at once: each would only repeat the same setup, which can take as long
    as THIRDPARTY_INSTALL_TIMEOUT_SEC.
    """
    for i, test_descriptor_str in enumerate(test_descriptor_strs):
        try:
            parallel_run_test(test_descriptor_str, fail_count, test_results, rerun, conf, env_vars,
                              job_log_prefix)
        except BuildUnrunnable as unrunnable:
            not_run = test_descriptor_strs[i:]
            logging.exception(
                f"{job_log_prefix}Could not set up or run the build in {conf.build_root} on "
                f"{socket.gethostname()}, not running: {', '.join(not_run)}")
            for not_run_descriptor_str in not_run:
                test_results.add(yb_dist_tests.TestResult(
                    exit_code=unrunnable.exit_code,
                    test_descriptor=yb_dist_tests.TestDescriptor(not_run_descriptor_str),
                    elapsed_time_sec=0.0,
                    failed_without_output=False,
                    artifact_paths=None,
                    artifact_copy_result=None,
                    spark_error_copy_result=None,
                    build_unrunnable=True,
                    worker_host=socket.gethostname()))
            return


def get_bash_shebang() -> str:
    # Prefer /usr/local/bin/bash as we install Bash 4+ there on macOS.
    if os.path.exists('/usr/local/bin/bash'):
        return '/usr/local/bin/bash'
    return '/usr/bin/env bash'


# How long this host has been up, or None if that cannot be read.
def read_uptime_sec() -> Optional[float]:
    try:
        if is_macos():
            # "{ sec = 1796160000, usec = 123456 } Tue Dec  1 12:00:00 2026"
            boot_time = subprocess.check_output(
                ['sysctl', '-n', 'kern.boottime'], text=True, timeout=10)
            boot_time_sec = re.search(r'\bsec = (\d+)', boot_time)
            if boot_time_sec is None:
                return None
            return time.time() - int(boot_time_sec.group(1))
        with open('/proc/uptime') as uptime_file:
            return float(uptime_file.read().split()[0])
    except (OSError, ValueError, IndexError, subprocess.SubprocessError):
        return None


# This is executed on a Spark executor as part of running a task. Returns what it spent time on.
def initialize_remote_task(conf: yb_dist_tests.TestConfig,
                           env_vars: Dict[str, str]) -> yb_dist_tests.WorkerSetupTimes:
    configure_logging()
    setup_times = yb_dist_tests.WorkerSetupTimes()

    # Re-applied on every task, not once per process: Spark reuses python workers
    # (spark.python.worker.reuse), so this process may have just run a task of the other job and
    # still carry its conf and env. Setting both here is what makes that reuse safe.
    conf.set_env_on_spark_worker(env_vars)
    if not conf.archive_for_workers:
        return setup_times

    from pyspark import SparkFiles  # type: ignore
    archive_name = os.path.basename(SparkFiles.get(conf.archive_for_workers))
    expected_archive_sha256sum = conf.archive_sha256sum
    assert expected_archive_sha256sum is not None

    worker_tmp_dir = os.path.abspath(SparkFiles.getRootDirectory())
    archive_path = os.path.join(worker_tmp_dir, archive_name)
    lock_path = '/tmp/yb_dist_tests_update_archive%s.lock' % (
            conf.yb_src_root.replace('/', '__'))
    if not conf.archive_storage_url and not os.path.exists(archive_path):
        raise IOError("Archive not found: %s" % archive_path)
    # We install the code into the same path where it was installed on the main build node (Jenkins
    # worker or dev server), but put it in as separate variable to have flexibility to change it
    # later.
    remote_yb_src_root = conf.yb_src_root
    remote_yb_src_job_dir = os.path.dirname(remote_yb_src_root)

    untar_script_path = os.path.join(
            worker_tmp_dir, 'untar_archive_once_%d.sh' % random.randint(0, 2**64))
    try:
        subprocess.check_call([
            'mkdir',
            '-p',
            remote_yb_src_job_dir])

        # We also copy the temporary script here for later reference.
        untar_script_path_for_reference = os.path.join(
                worker_tmp_dir, 'untar_archive_once.sh')
        bash_shebang = get_bash_shebang()
        with open(untar_script_path, 'w') as untar_script_file:
            # Do the locking using the flock command in Bash -- file locking in Python is painful.
            # Some curly braces in the script template are escaped as "{{" and }}".

            untar_script_file.write(UNTAR_SCRIPT_TEMPLATE.format(
                archive_path=archive_path,
                archive_sha_file_name=ARCHIVE_SHA_FILE_NAME,
                bash_shebang=bash_shebang,
                expected_archive_sha256sum=expected_archive_sha256sum,
                extracted_suffix=UNTAR_SCRIPT_EXTRACTED_SUFFIX,
                lock_held_suffix=UNTAR_SCRIPT_LOCK_HELD_SUFFIX,
                lock_path=lock_path,
                remote_yb_src_job_dir=remote_yb_src_job_dir,
                remote_yb_src_root=remote_yb_src_root,
                take_lock=(UNTAR_SCRIPT_LOCK_HELD_CMD if conf.archive_storage_url
                           else UNTAR_SCRIPT_TAKE_LOCK_CMD),
                untar_script_path=untar_script_path,
                untar_script_path_for_reference=untar_script_path_for_reference))
        os.chmod(untar_script_path, 0o755)
        if conf.archive_storage_url:
            # Not sent through Spark. One hold of the lock covers the download and the untar
            # script: released in between, another task could replace the tree after it was found
            # in place (the script would then look for an archive that was never downloaded), or
            # start a second download of an archive that is about to be extracted.
            lock_wait_start_sec = time.time()
            with hold_archive_lock(lock_path) as lock_fd:
                download_start_sec = time.time()
                setup_times.lock_wait_sec = download_start_sec - lock_wait_start_sec
                setup_times.downloaded = fetch_archive_from_storage_if_needed(conf, archive_path)
                extract_start_sec = time.time()
                setup_times.download_sec = extract_start_sec - download_start_sec
                subprocess.check_call(untar_script_path, pass_fds=(lock_fd,))
                setup_times.extract_sec = time.time() - extract_start_sec
        else:
            # The script waits for the lock itself, behind another task's extraction if one is
            # running, and says when it got it.
            script_start_sec = time.time()
            subprocess.check_call(untar_script_path)
            script_end_sec = time.time()
            lock_held_sec = min(script_end_sec, max(script_start_sec, os.path.getmtime(
                untar_script_path + UNTAR_SCRIPT_LOCK_HELD_SUFFIX)))
            setup_times.lock_wait_sec = lock_held_sec - script_start_sec
            setup_times.extract_sec = script_end_sec - lock_held_sec
        setup_times.extracted = os.path.exists(untar_script_path + UNTAR_SCRIPT_EXTRACTED_SUFFIX)

    except subprocess.CalledProcessError as e:
        logging.exception(f"Error initializing the remote task:\n"
                          f"STDOUT: {e.stdout}\n"
                          f"STDERR: {e.stderr}")
        raise e

    finally:
        for left_over_path in (untar_script_path,
                               untar_script_path + UNTAR_SCRIPT_LOCK_HELD_SUFFIX,
                               untar_script_path + UNTAR_SCRIPT_EXTRACTED_SUFFIX):
            if os.path.exists(left_over_path):
                os.remove(left_over_path)
    return setup_times


def list_test_descriptors(conf: yb_dist_tests.TestConfig,
                          rel_test_path: str) -> List[str]:
    """
    This function lists all individual tests within a C++ test program.
    """
    os.environ['BUILD_ROOT'] = conf.build_root
    install_thirdparty_if_missing(conf)

    list_tests_cmd_line = [
            os.path.join(conf.build_root, rel_test_path), '--gtest_list_tests']

    try:
        prog_result = command_util.run_program(list_tests_cmd_line)
    except OSError as ex:
        logging.exception("Failed running the command: %s", list_tests_cmd_line)
        raise

    # --gtest_list_tests gives us the following output format:
    #  TestSplitArgs.
    #    Simple
    #    SimpleWithSpaces
    #    SimpleWithQuotes
    #    BadWithQuotes
    #    Empty
    #    Error
    #    BloomFilterReverseCompatibility
    #    BloomFilterWrapper
    #    PrefixExtractorFullFilter
    #    PrefixExtractorBlockFilter
    #    PrefixScan
    #    OptimizeFiltersForHits
    #  BloomStatsTestWithParam/BloomStatsTestWithParam.
    #    BloomStatsTest/0  # GetParam() = (true, true)
    #    BloomStatsTest/1  # GetParam() = (true, false)
    #    BloomStatsTest/2  # GetParam() = (false, false)
    #    BloomStatsTestWithIter/0  # GetParam() = (true, true)
    #    BloomStatsTestWithIter/1  # GetParam() = (true, false)
    #    BloomStatsTestWithIter/2  # GetParam() = (false, false)

    current_test: Optional[str] = None
    test_descriptors: List[str] = []
    test_descriptor_prefix = rel_test_path + TEST_DESCRIPTOR_SEPARATOR
    for line in prog_result.stdout.split("\n"):
        if ('Starting tracking the heap' in line or 'Dumping heap profile to' in line):
            continue
        line = line.rstrip()
        trimmed_line = HASH_COMMENT_RE.sub('', line.strip()).strip()
        if line.startswith('  '):
            assert current_test is not None
            test_descriptors.append(test_descriptor_prefix + current_test + trimmed_line)
        else:
            current_test = trimmed_line

    return test_descriptors


def get_username() -> str:
    try:
        return os.getlogin()
    except OSError as ex:
        logging.warning(("Got an OSError trying to get the current user name, " +
                         "trying a workaround: {}").format(ex))
        # https://github.com/gitpython-developers/gitpython/issues/39
        try:
            return pwd.getpwuid(os.getuid()).pw_name
        except KeyError as ex:
            user_from_env = os.getenv('USER')
            if user_from_env:
                return user_from_env
            id_output = subprocess.check_output('id').strip().decode('utf-8')
            ID_OUTPUT_RE = re.compile(r'^uid=\d+[(]([^)]+)[)]\s.*')
            match = ID_OUTPUT_RE.match(id_output)
            if match:
                return match.group(1)
            logging.warning(
                "Could not get user name from the environment, and could not parse 'id' output: %s",
                id_output)
            raise ex


def get_mac_shared_nfs(path: str) -> str:
    LOCAL_PATH = "/Volumes/share"
    if not path.startswith(LOCAL_PATH):
        raise ValueError("Local path %s does not start with expected prefix '%s'.\n" %
                         (path, LOCAL_PATH))
    relpath = path[len(LOCAL_PATH):]
    yb_build_host = os.environ.get('YB_BUILD_HOST')
    if yb_build_host is None:
        raise ValueError("The YB_BUILD_HOST environment variable is not set")
    return "/Volumes/net/v1/" + yb_build_host + relpath


def get_jenkins_job_name() -> Optional[str]:
    return os.environ.get('JOB_NAME')


def get_jenkins_job_name_path_component() -> str:
    jenkins_job_name = get_jenkins_job_name()
    if jenkins_job_name:
        # JOB_NAME has '/' for folder-nested jobs (e.g. 'users/<job>'); replace it so this stays a
        # single path component: it's used as a directory and inside a filename, where a stray
        # '/' would create an unintended, never-mkdir'd subdirectory.
        return "job_" + jenkins_job_name.replace('/', '_')

    return "unknown_jenkins_job"


def get_report_parent_dir(conf: yb_dist_tests.TestConfig, report_base_dir: str) -> str:
    """
    @return a directory to store build report, relative to the given base directory. Path components
            are based on build type, Jenkins job name, etc.
    """
    return os.path.join(
        report_base_dir,
        conf.build_type,
        get_jenkins_job_name_path_component())


def save_json_to_paths(
        short_description: str,
        json_data: Any,
        output_paths: List[str],
        should_gzip: bool = False) -> None:
    """
    Saves the given JSON-friendly data structure to the list of paths (exact copy at each path),
    optionally gzipping the output.
    """
    json_data_str = json.dumps(json_data, sort_keys=True, indent=2) + "\n"

    for output_path in output_paths:
        if output_path is None:
            continue

        assert output_path.endswith('.json'), \
            "Expected output path to end with .json: {}".format(output_path)
        final_output_path = output_path + ('.gz' if should_gzip else '')
        logging.info("Saving {} to {}".format(short_description, final_output_path))
        if should_gzip:
            with gzip.open(final_output_path, 'wb') as output_file_plain:
                output_file_plain.write(json_data_str.encode('utf-8'))
        else:
            with open(final_output_path, 'w') as output_file_gzip:
                output_file_gzip.write(json_data_str)


def covered_sec(intervals: List[Tuple[float, float]]) -> float:
    """The length of time the (start, end) intervals cover, an overlap counted once."""
    total_sec = 0.0
    covered_until_sec = float('-inf')
    for start_sec, end_sec in sorted(intervals):
        if end_sec > covered_until_sec:
            total_sec += end_sec - max(start_sec, covered_until_sec)
            covered_until_sec = end_sec
    return total_sec


def summarize_worker_time(results: List[yb_dist_tests.TestResult]) -> Dict[str, Any]:
    """
    What a job's workers spent their time on, from the results of its tests. Leaves out results
    that carry no worker or start time: one not built by a task, or of a test that did not run
    because its build could not (TestResult.build_unrunnable).

    - workers, tests: how many workers ran the tests, and how many tests.
    - setups: how many times a task downloaded or extracted the archive.
    - lock_wait_sec, download_sec, extract_sec, build_check_sec, test_sec: each phase summed over
      the tests. Tasks that run at the same time on one worker each add their own, so a sum can
      exceed the span.
    - worker_span_sec: each worker's time from the start of its first setup to the end of its last
      test, summed.
    - worker_busy_sec: the part of that in which a setup or a test of the job was running on the
      worker, counted once where several ran at the same time. The rest of the span is what the
      tasks did after their tests (copying logs and artifacts, closing the test in CSI), the
      worker's waits for its next task, and other jobs' tasks.
    - median_worker_uptime_at_first_task_sec: how long the workers had been up when the job's
      first task reached them.
    """
    by_host: Dict[str, List[yb_dist_tests.TestResult]] = defaultdict(list)
    for result in results:
        if result.worker_host is not None and result.start_time_sec is not None:
            by_host[result.worker_host].append(result)
    timed = [result for host_results in by_host.values() for result in host_results]

    def setup_of(result: yb_dist_tests.TestResult) -> yb_dist_tests.WorkerSetupTimes:
        return result.setup_times or yb_dist_tests.WorkerSetupTimes()

    def setup_and_test(result: yb_dist_tests.TestResult) -> Tuple[float, float]:
        times = setup_of(result)
        start_sec = cast(float, result.start_time_sec)
        return (start_sec - times.lock_wait_sec - times.download_sec - times.extract_sec -
                times.build_check_sec,
                start_sec + result.elapsed_time_sec)

    span_sec = 0.0
    busy_sec = 0.0
    first_task_uptimes_sec = []
    for host_results in by_host.values():
        intervals = [setup_and_test(result) for result in host_results]
        span_sec += max(end_sec for _, end_sec in intervals) - min(
            start_sec for start_sec, _ in intervals)
        busy_sec += covered_sec(intervals)
        first = min(host_results, key=lambda result: cast(float, result.start_time_sec))
        if first.worker_uptime_sec is not None:
            first_task_uptimes_sec.append(first.worker_uptime_sec)
    first_task_uptimes_sec.sort()
    return dict(
        workers=len(by_host),
        tests=len(timed),
        setups=sum(1 for result in timed
                   if setup_of(result).downloaded or setup_of(result).extracted),
        lock_wait_sec=round(sum(setup_of(result).lock_wait_sec for result in timed), 1),
        download_sec=round(sum(setup_of(result).download_sec for result in timed), 1),
        extract_sec=round(sum(setup_of(result).extract_sec for result in timed), 1),
        build_check_sec=round(sum(setup_of(result).build_check_sec for result in timed), 1),
        test_sec=round(sum(result.elapsed_time_sec for result in timed), 1),
        worker_span_sec=round(span_sec, 1),
        worker_busy_sec=round(busy_sec, 1),
        median_worker_uptime_at_first_task_sec=(
            round(first_task_uptimes_sec[len(first_task_uptimes_sec) // 2], 1)
            if first_task_uptimes_sec else None))


def save_report(
        conf: yb_dist_tests.TestConfig,
        report_base_dir: str,
        results: List[yb_dist_tests.TestResult],
        total_elapsed_time_sec: float,
        gzip_full_report: bool,
        save_to_build_dir: bool = False) -> None:
    historical_report_path = None

    if report_base_dir:
        historical_report_parent_dir = get_report_parent_dir(conf, report_base_dir)

        if not os.path.isdir(historical_report_parent_dir):
            try:
                os.makedirs(historical_report_parent_dir)
            except OSError as exc:
                if exc.errno == errno.EEXIST and os.path.isdir(historical_report_parent_dir):
                    pass
                raise

        try:
            username = get_username()
        except:  # noqa
            logging.error("Could not get username, using 'unknown_user':\n%s",
                          traceback.format_exc())
            username = "unknown_user"

        historical_report_path = os.path.join(
                historical_report_parent_dir,
                '{}.json'.format('_'.join([
                    conf.build_type,
                    time.strftime('%Y-%m-%dT%H_%M_%S'),
                    username,
                    get_jenkins_job_name_path_component(),
                    os.environ.get('BUILD_ID', 'unknown')])))

    test_reports_by_descriptor = {}
    for result in results:
        test_descriptor = result.test_descriptor
        test_report_dict = dict(
            elapsed_time_sec=result.elapsed_time_sec,
            exit_code=result.exit_code,
            language=test_descriptor.language,
            artifact_paths=result.artifact_paths,
            worker_host=result.worker_host,
            start_time_sec=result.start_time_sec,
            worker_uptime_sec=result.worker_uptime_sec,
            setup_times=(dataclasses_asdict(result.setup_times)
                         if result.setup_times is not None else None)
        )
        test_reports_by_descriptor[test_descriptor.descriptor_str] = test_report_dict
        error_output_path = test_descriptor.rel_error_output_path
        if os.path.isfile(error_output_path):
            test_report_dict['error_output_path'] = os.path.relpath(
                error_output_path, conf.yb_src_root)

    jenkins_env_var_values = {}
    for jenkins_env_var_name in JENKINS_ENV_VARS:
        if jenkins_env_var_name in os.environ:
            if jenkins_env_var_name == 'CSI_TOKEN':
                jenkins_env_var_values[jenkins_env_var_name] = 'XXXX'
            else:
                jenkins_env_var_values[jenkins_env_var_name] = os.environ[jenkins_env_var_name]

    report = dict(
        conf=vars(conf),
        total_elapsed_time_sec=total_elapsed_time_sec,
        jenkins_env_vars=jenkins_env_var_values,
        worker_time=summarize_worker_time(results),
        tests=test_reports_by_descriptor)

    full_report_paths = []
    if historical_report_path:
        full_report_paths.append(historical_report_path)
    if save_to_build_dir:
        full_report_paths.append(os.path.join(conf.build_root, 'full_build_report.json'))

    save_json_to_paths('full build report', report, full_report_paths, should_gzip=gzip_full_report)

    if save_to_build_dir:
        del report['tests']
        short_report_path = os.path.join(conf.build_root, 'short_build_report.json')
        save_json_to_paths('short build report', report, [short_report_path], should_gzip=False)


def is_one_shot_test(rel_binary_path: str) -> bool:
    if rel_binary_path in ONE_SHOT_TESTS:
        return True
    for non_gtest_test in ONE_SHOT_TESTS:
        if rel_binary_path.endswith('/' + non_gtest_test):
            return True
    return False


def collect_cpp_tests(
        conf: yb_dist_tests.TestConfig,
        cpp_test_program_filter_list: List[str],
        test_descriptor_filter_list: List[str]) -> List[yb_dist_tests.TestDescriptor]:
    """
    Collect C++ test programs to run.
    @param cpp_test_program_filter_list: a list of C++ test program names to be used as a filter
    @param test_descriptor_filter_list: a list of individual test cases to be used as a filter
    """

    logging.info("Collecting the list of C++ test programs (locally; not a Spark job)")
    start_time_sec = time.time()
    build_root_realpath = os.path.realpath(conf.build_root)
    ctest_cmd_result = command_util.run_program(
            ['/bin/bash',
             '-c',
             'cd "{}" && YB_LIST_CTEST_TESTS_ONLY=1 ctest -j8 --verbose'.format(
                 build_root_realpath)])
    test_programs = []

    for line in ctest_cmd_result.stdout.split("\n"):
        re_match = CTEST_TEST_PROGRAM_RE.match(line)
        if re_match:
            ctest_test_program = re_match.group(1)
            if ctest_test_program.startswith('/'):
                ctest_test_program = os.path.realpath(ctest_test_program)
            rel_ctest_prog_path = os.path.relpath(
                    os.path.realpath(ctest_test_program),
                    build_root_realpath)
            if rel_ctest_prog_path.startswith('../'):
                raise ValueError(
                    "Relative path to a ctest test binary ended up starting with '../', something "
                    "must be wrong: %s" % rel_ctest_prog_path)
            test_programs.append(rel_ctest_prog_path)

    test_programs = sorted(set(test_programs))
    elapsed_time_sec = time.time() - start_time_sec
    logging.info("Collected %d test programs in %.2f sec" % (
        len(test_programs), elapsed_time_sec))

    if cpp_test_program_filter_list:
        cpp_test_program_filter = set(cpp_test_program_filter_list)
        unfiltered_test_programs = test_programs

        # test_program contains test paths relative to the root directory (including directory
        # names), and cpp_test_program_filter contains basenames only.
        test_programs = sorted(set([
                test_program for test_program in test_programs
                if os.path.basename(test_program) in cpp_test_program_filter
            ]))

        logging.info("Filtered down to %d test programs using the list from test conf file" %
                     len(test_programs))
        if unfiltered_test_programs and not test_programs:
            # This means we've filtered the list of C++ test programs down to an empty set.
            logging.info(
                    ("NO MATCHING C++ TEST PROGRAMS FOUND! Test programs from conf file: {}, "
                     "collected from ctest before filtering: {}").format(
                         set_to_comma_sep_str(cpp_test_program_filter),
                         set_to_comma_sep_str(unfiltered_test_programs)))

    if not test_programs:
        logging.info("Found no test programs")
        return []

    fine_granularity_gtest_programs = []
    one_shot_test_programs = []
    for test_program in test_programs:
        if is_one_shot_test(test_program):
            one_shot_test_programs.append(test_program)
        else:
            fine_granularity_gtest_programs.append(test_program)

    logging.info(("Found {} gtest test programs where tests will be run separately, "
                  "{} test programs to be run on one shot").format(
                    len(fine_granularity_gtest_programs),
                    len(one_shot_test_programs)))

    test_programs = fine_granularity_gtest_programs
    logging.info(
        "Collecting gtest tests for {} test programs where tests will be run separately".format(
            len(test_programs)))

    start_time_sec = time.time()

    all_test_programs = fine_granularity_gtest_programs + one_shot_test_programs
    if len(all_test_programs) <= 5:
        app_name_details = ['test programs: [{}]'.format(', '.join(all_test_programs))]
    else:
        app_name_details = ['{} test programs'.format(len(all_test_programs))]

    test_descriptor_strs = one_shot_test_programs
    for test_program in test_programs:
        test_descriptor_strs.extend(list_test_descriptors(conf, test_program))

    elapsed_time_sec = time.time() - start_time_sec
    logging.info(
        f"Collected the list of {len(test_descriptor_strs)} gtest tests in "
        f"{elapsed_time_sec:.2f} sec wallclock time")
    for test_descriptor_str in test_descriptor_strs:
        if 'YB_DISABLE_TEST_IN_' in test_descriptor_str:
            raise RuntimeError(
                f"For test descriptor '{test_descriptor_str}': " +
                "YB_DISABLE_TEST_IN_... is not allowed in final C++ test names, i.e. test names " +
                "reported using --gtest_list_test. This could happen when trying to use " +
                "YB_DISABLE_TEST_IN_TSAN or YB_DISABLE_TEST_IN_SANITIZERS in a parameterized " +
                "test with TEST_P. For parameterized tests, please use " +
                "YB_SKIP_TEST_IN_TSAN() as the first line of the test instead."
            )

    if test_descriptor_filter_list:
        cpp_test_descriptor_filter_list = [
            test_descriptor for test_descriptor in test_descriptor_filter_list
            # C++ tests have TEST_DESCRIPTOR_SEPARATOR in the test descriptor.
            # Also remove tests that are not in the cpp_test_program_filter_list.
            if (TEST_DESCRIPTOR_SEPARATOR in test_descriptor and
                (not cpp_test_program_filter_list or
                 os.path.basename(test_descriptor.split(TEST_DESCRIPTOR_SEPARATOR)[0])
                 in cpp_test_program_filter_list))
        ]
        missing_tests = [
            test_descriptor for test_descriptor in cpp_test_descriptor_filter_list
            if test_descriptor not in test_descriptor_strs
        ]
        if missing_tests:
            raise RuntimeError(f"Missing tests: {missing_tests}")
        test_descriptor_strs = cpp_test_descriptor_filter_list

    return [yb_dist_tests.TestDescriptor(s) for s in test_descriptor_strs]


def is_writable(dir_path: str) -> bool:
    return os.access(dir_path, os.W_OK)


def is_parent_dir_writable(file_path: str) -> bool:
    return is_writable(os.path.dirname(file_path))


def fatal_error(msg: str) -> None:
    logging.error("Fatal: " + msg)
    raise RuntimeError(msg)


def get_java_test_descriptors(
        conf: yb_dist_tests.TestConfig,
        test_descriptor_filter_list: List[str]) -> List[yb_dist_tests.TestDescriptor]:
    java_test_list_path = os.path.join(conf.build_root, 'java_test_list.txt')
    if not os.path.exists(java_test_list_path):
        raise IOError(
            "Java test list not found at '%s'. Please run ./yb_build.sh --collect-java-tests to "
            "generate the test list file." % java_test_list_path)
    with open(java_test_list_path) as java_test_list_file:
        java_test_descriptors = []
        for line in java_test_list_file:
            line = line.strip()
            if not line:
                continue
            if not test_descriptor_filter_list or line in test_descriptor_filter_list:
                java_test_descriptors.append(yb_dist_tests.TestDescriptor(line))
    if not java_test_descriptors:
        raise RuntimeError("Could not find any Java tests in '%s'" % java_test_list_path)

    logging.info("Found %d Java tests", len(java_test_descriptors))

    if test_descriptor_filter_list:
        java_descriptor_strs = {td.descriptor_str for td in java_test_descriptors}
        missing_tests = [
            test_descriptor for test_descriptor in test_descriptor_filter_list
            # Java tests do not have TEST_DESCRIPTOR_SEPARATOR in the test descriptor.
            if (TEST_DESCRIPTOR_SEPARATOR not in test_descriptor and
                test_descriptor not in java_descriptor_strs)
        ]
        if missing_tests:
            raise RuntimeError(f"Missing tests: {missing_tests}")

    return java_test_descriptors


def collect_tests(conf: yb_dist_tests.TestConfig,
                  args: argparse.Namespace) -> List[yb_dist_tests.TestDescriptor]:
    test_conf = {}
    if args.test_conf:
        with open(args.test_conf) as test_conf_file:
            test_conf = json.load(test_conf_file)
        if args.run_cpp_tests and not test_conf['run_cpp_tests']:
            logging.info("The test configuration file says that C++ tests should be skipped")
            args.run_cpp_tests = False
        if args.run_java_tests and not test_conf['run_java_tests']:
            logging.info(
                "The test configuration file says that Java tests should be skipped")
            args.run_java_tests = False
        if 'test_filter_re' in test_conf:
            args.test_filter_re = test_conf['test_filter_re']

    test_descriptor_filter_list = []
    if is_macos() and os.environ.get('YB_RUN_ALL_MAC_TESTS') != '1':
        test_data_base_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'test_data')
        with open(os.path.join(test_data_base_dir, 'mac_tests.txt')) as f:
            test_descriptor_filter_list = [
                line.strip() for line in f.readlines()
                if line.strip() and not line.startswith('#')
            ]
        logging.info("This is macOS, filtering down to %d tests", len(test_descriptor_filter_list))

    cpp_test_descriptors = []
    if args.run_cpp_tests:
        cpp_test_programs = cast(List[str], test_conf.get('cpp_test_programs'))
        cpp_test_descriptors = collect_cpp_tests(conf, cpp_test_programs,
                                                 test_descriptor_filter_list)

    java_test_descriptors = []
    if args.run_java_tests:
        java_test_descriptors = get_java_test_descriptors(conf, test_descriptor_filter_list)

    test_descriptors = sorted(java_test_descriptors) + sorted(cpp_test_descriptors)

    if args.test_filter_re:
        test_filter_re_compiled = re.compile(args.test_filter_re)
        num_tests_before_filtering = len(test_descriptors)
        test_descriptors = [
            test_descriptor for test_descriptor in test_descriptors
            # Use search() instead of match() to allow matching anywhere in the string.
            if test_filter_re_compiled.search(test_descriptor.descriptor_str_without_attempt_index)
        ]
        logging.info(
            "Filtered %d tests using regular expression %s to %d tests",
            num_tests_before_filtering,
            args.test_filter_re,
            len(test_descriptors)
        )

    return test_descriptors


def load_test_list(test_list_path: str) -> List[yb_dist_tests.TestDescriptor]:
    logging.info("Loading test list from %s", test_list_path)
    test_descriptors = []
    with open(test_list_path, 'r') as input_file:
        for line in input_file:
            line = line.strip()
            if line:
                test_descriptors.append(yb_dist_tests.TestDescriptor(line))
    return test_descriptors


def propagate_env_vars() -> None:
    num_propagated = 0
    for env_var_name in JENKINS_ENV_VARS:
        if env_var_name in os.environ:
            propagated_env_vars[env_var_name] = os.environ[env_var_name]
            num_propagated += 1

    for env_var_name, env_var_value in os.environ.items():
        if (env_var_name.startswith(PROPAGATED_ENV_VAR_PREFIX) and
                # Skip YB_SCRIPT_PATH_... variables, the scripts on the worker can set them.
                not env_var_name.startswith('YB_SCRIPT_PATH_')):
            propagated_env_vars[env_var_name] = env_var_value
            logging.info("Propagating env var %s (value: %s) to Spark workers",
                         env_var_name, env_var_value)
            num_propagated += 1
    logging.info("Number of propagated environment variables: %s", num_propagated)


# Substrings Spark puts in the Py4J error when a job was cancelled on purpose rather than lost.
# Only a fallback: our own monitor_fail_count sets cancel_requested below, so this wording (which
# shifts between Spark versions) is checked just to recognize a cancellation we did not ask for,
# e.g. an operator killing the job from the Spark UI.
# Don't match on the word "cancelled" alone: Spark also words context shutdown as
# "Job N cancelled because SparkContext was shut down", which must classify as lost (re-submit on
# a fresh context).
SPARK_JOB_CANCELLED_MESSAGES = (
    "cancelled as part of cancellation of all jobs",
    "part of cancelled job group",
)


# This action is a spark job, not individual task. cancel_requested is set by this job's
# monitor_fail_count strictly before it cancels the job, so on failure it says for sure whether we
# killed the job ourselves - no parsing of Spark's error wording, which differs between
# cancelAllJobs and cancelJobGroup and between Spark versions.
def run_spark_action(action: Any, job_group: str, cancel_requested: threading.Event) -> Any:
    import py4j  # type: ignore
    g_cancelled_job_groups.discard(job_group)
    results = None
    try:
        results = action()
    except py4j.protocol.Py4JJavaError as e:
        if cancel_requested.is_set():
            # Ours. The threshold was reached even if a concurrent infrastructure failure got to
            # the exception before our cancellation, so not re-submitting is right either way.
            g_cancelled_job_groups.add(job_group)
            log_heading("Spark job was killed after hitting test failure threshold of {}".format(
                        g_max_num_test_failures))
        elif any(msg in str(e) for msg in SPARK_JOB_CANCELLED_MESSAGES):
            # Cancelled, but not by us - someone or something outside this driver. Honor it
            # (re-submitting would restart what was cancelled), but do not claim the threshold.
            g_cancelled_job_groups.add(job_group)
            logging.warning("Spark job %s was cancelled outside this driver; "
                            "not re-submitting: %s", job_group, e)
        else:
            # Partial results are still collected from the accumulator by the caller, and any
            # test attempts left without a result can be re-submitted
            # (see run_tests_job_with_resubmits).
            logging.exception("Spark job failed to run!")
    return results


# A time as CSI reports it for a test: ISO 8601 in UTC, e.g. 2026-01-31T10:20:30.123Z.
def parse_csi_time(value: str) -> float:
    time_format = '%Y-%m-%dT%H:%M:%S.%f%z' if '.' in value else '%Y-%m-%dT%H:%M:%S%z'
    return datetime.strptime(value, time_format).timestamp()


# The expected run time of this lane's tests, in seconds, from the file the pipeline wrote from a
# previous CSI launch of the lane. One test per line: its uniqueId (the descriptor without the
# attempt index), and the start and end time CSI recorded for it, separated by tabs. Lines that do
# not parse are skipped: an estimate is then missing for that test, which only leaves it alone in
# its task. Bytes that are not UTF-8 are replaced and cannot fail the read: such a line then names
# no test, or does not parse.
def load_test_durations(path: str) -> Dict[str, float]:
    durations: Dict[str, float] = {}
    num_bad_lines = 0
    with open(path, 'r', encoding='utf-8', errors='replace') as input_file:
        for line in input_file:
            line = line.strip()
            if not line:
                continue
            fields = line.split('\t')
            try:
                if len(fields) != 3:
                    raise ValueError(line)
                seconds = parse_csi_time(fields[2].strip()) - parse_csi_time(fields[1].strip())
                if seconds < 0:
                    raise ValueError(line)
            except ValueError:
                num_bad_lines += 1
                continue
            durations[fields[0].strip()] = seconds
    logging.info("Loaded the expected run time of %d tests from %s (%d lines skipped)",
                 len(durations), path, num_bad_lines)
    return durations


# The cores of the cluster that applications other than this one hold, as the Spark master reports
# them, or None when the master's web UI is not known or does not answer. A worker has one core
# here, so this is the number of executors other applications have on the cluster now.
def get_cores_of_other_apps() -> Optional[int]:
    import urllib.request
    if not g_spark_master_ui_url:
        return None
    status_url = g_spark_master_ui_url.rstrip('/') + '/json/'
    try:
        own_app_id = getattr(spark_context, 'applicationId', None)
        with urllib.request.urlopen(status_url, timeout=SPARK_MASTER_UI_TIMEOUT_SEC) as response:
            status = json.loads(response.read().decode('utf-8'))
        return sum(
            int(app['cores']) for app in status['activeapps'] if app['id'] != own_app_id)
    except Exception as ex:
        logging.warning(
            "Could not read the cores other applications hold from %s: %s", status_url, ex)
        return None


# Groups test attempts into Spark tasks of at most target_sec of expected run time each, first-fit
# over the attempts from the longest down. Alone in its task: an attempt whose test has no expected
# run time, or one of target_sec or more. Two attempts of one test never share a task.
def pack_tests(
        test_descriptors: List[yb_dist_tests.TestDescriptor],
        expected_sec_by_test: Dict[str, float],
        target_sec: float) -> List[List[yb_dist_tests.TestDescriptor]]:
    def expected_sec(test_descriptor: yb_dist_tests.TestDescriptor) -> float:
        return expected_sec_by_test.get(
            test_descriptor.descriptor_str_without_attempt_index, math.inf)

    alone: List[List[yb_dist_tests.TestDescriptor]] = []
    packs: List[List[yb_dist_tests.TestDescriptor]] = []
    pack_sec: List[float] = []
    pack_test_names: List[Set[str]] = []
    for test_descriptor in sorted(test_descriptors, key=expected_sec, reverse=True):
        test_sec = expected_sec(test_descriptor)
        if test_sec >= target_sec:
            alone.append([test_descriptor])
            continue
        test_name = test_descriptor.descriptor_str_without_attempt_index
        for i in range(len(packs)):
            if pack_sec[i] + test_sec <= target_sec and test_name not in pack_test_names[i]:
                packs[i].append(test_descriptor)
                pack_sec[i] += test_sec
                pack_test_names[i].add(test_name)
                break
        else:
            packs.append([test_descriptor])
            pack_sec.append(test_sec)
            pack_test_names.append({test_name})
    return alone + packs


# Decides the Spark tasks of a job: for each task, the test attempts it runs in sequence on one
# executor.
#
# A task normally runs one test, and with dynamic allocation every task waiting asks for an executor
# of its own. An executor sets up the build tree before its first test, which takes minutes, so a
# job of short tests on a cluster with free workers pays one setup per test. With packing
# (--pack_target_sec) a task holds about that much expected run time, and the job asks for as many
# executors as it has such tasks. Executors still pull tasks from one queue, so a slow task only
# means its executor takes fewer of them.
#
# Every rule falls back to one test per task, which is exactly a job without packing:
#   - A job of more than PACK_MAX_TESTS test attempts is not packed.
#   - A test with no expected run time, or one at least as long as the target, is alone in its task
#     (pack_tests). Tests in one task run in a fixed sequence, so an estimate that is too low makes
#     the tests behind a slow one wait, where a test alone costs at most one setup.
#   - A job is packed only if at least PACK_MIN_KNOWN_RATIO of its tests have an expected run time.
#   - Two attempts of one test never share a task (pack_tests), so repetitions of a test keep being
#     spread over executors the way separate tasks are.
#   - A job is packed only if other applications hold enough of the cluster's cores now: one for
#     each of the job's tasks, and as many as the nodes the cluster scaling daemon would give the
#     job by itself with one test per task (SCALING_DAEMON_TASKS_PER_NODE tests a node, at least
#     one). The daemon sizes a cluster by the number of tasks running and waiting, which assumes
#     one test per task, so a packed job that needed the cluster to grow would get far too few
#     nodes. Cores that other applications hold belong to a cluster that is in use: the job waits
#     for them to come free and takes one per task. Cores nobody holds do not count, nor do the
#     ones this application holds from an earlier job: the daemon removes idle workers within a
#     pass or two, and every worker once no task is running or waiting on the cluster. A job that
#     shares the Spark context with another one (shares_context) counts half of those cores as
#     its own.
#
# What a packed task changes when its executor is lost (a worker can go away under a running task):
# Spark runs the task again, as it does for a task of one, but the results of the tests that had
# finished in it never reached the driver, so those run and report a second time. A test that
# failed before the loss still counts as failed, from what CSI recorded (csi_report.create_test);
# without CSI, a test that fails and then passes in the second run is taken as passed. A pack's
# failures also reach the failure limit only when the pack ends.
#
# Expected run times come from --test_durations_file for the main pass. For the jobs after it (the
# re-runs of failed tests, on the diff and on the baseline, and the new-test repetitions) they are
# the times the main pass just measured in this build.
#
# TODO(DEVOPS-4058): this leaves two task models, one test per task and packed tasks, with the
# rules above choosing between them. Once packing has run in production for a while, make packed
# tasks the only model: an expected run time for every test, with a default where there is no
# history, and a cluster scaling daemon that sizes a cluster by packed tasks, so that the
# cluster-size rule can go.
def plan_spark_tasks(
        test_descriptors: List[yb_dist_tests.TestDescriptor],
        job_group: str,
        shares_context: bool) -> List[List[yb_dist_tests.TestDescriptor]]:
    one_test_per_task = [[test_descriptor] for test_descriptor in test_descriptors]
    num_tests = len(test_descriptors)
    if g_pack_target_sec <= 0 or num_tests < 2:
        return one_test_per_task

    def not_packed(reason: str) -> List[List[yb_dist_tests.TestDescriptor]]:
        logging.info("Job %s: one test per task for its %d tests: %s",
                     job_group, num_tests, reason)
        return one_test_per_task

    if num_tests > PACK_MAX_TESTS:
        return not_packed("more than %d" % PACK_MAX_TESTS)

    known_sec = [
        g_expected_test_time_sec[test_descriptor.descriptor_str_without_attempt_index]
        for test_descriptor in test_descriptors
        if test_descriptor.descriptor_str_without_attempt_index in g_expected_test_time_sec]
    if len(known_sec) < PACK_MIN_KNOWN_RATIO * num_tests:
        return not_packed("only %d of them have an expected run time" % len(known_sec))

    other_cores = get_cores_of_other_apps()
    if other_cores is None:
        return not_packed("the cores other applications hold on the cluster are not known")
    if shares_context:
        other_cores //= 2

    # The nodes the scaling daemon would give this job by itself with one test per task.
    unpacked_nodes = max(1, num_tests // SCALING_DAEMON_TASKS_PER_NODE)
    packs = pack_tests(test_descriptors, g_expected_test_time_sec, g_pack_target_sec)
    if max(len(packs), unpacked_nodes) > other_cores:
        return not_packed(
            "%d tasks of %d sec, or the %d nodes it would get with one test per task, are more "
            "than the %d cores of other applications it can count on" %
            (len(packs), g_pack_target_sec, unpacked_nodes, other_cores))
    logging.info(
        "Job %s: %d tests packed into %d task(s) of at most %d sec of expected run time each "
        "(%.0f sec expected for %d tests, %d tests without an expected run time, %d cores of "
        "other applications to count on)", job_group, num_tests, len(packs), g_pack_target_sec,
        sum(known_sec), len(known_sec), num_tests - len(known_sec), other_cores)
    return packs


# Run the tests in parallel on Spark. This is executed on the main Spark driver.
def run_tests_job(test_descriptors: List[yb_dist_tests.TestDescriptor], rerun: bool,
                  conf: yb_dist_tests.TestConfig,
                  env_vars: Dict[str, str],
                  job_group: str,
                  shares_context: bool,
                  stop_on_failure_limit: bool = True) -> List[yb_dist_tests.TestResult]:
    # Every job states its own tree conf, CSI env, and job group. shares_context says whether
    # another job runs next to this one in the same SparkContext, which the concurrent phase does
    # (the diff's failed tests + the same failed tests on the baseline).
    #
    # The cancellation use needs pyspark's pinned-thread mode, where each python thread keeps one
    # JVM thread. That is the default behaviour since Spark 3.2. Without it, py4j takes a
    # connection from a pool for each call, so this setJobGroup and the collect() below can run on
    # different JVM threads. The group is a JVM thread-local, so the job then gets no group, or a
    # stale group from an earlier job. Its monitor_fail_count then cancels nothing, or cancels
    # another job. A job that does not share the context is unaffected: it cancels everything.
    spark_context.setJobGroup(job_group, job_group)  # type: ignore
    # Rather than collect results from RDD dataset, accumulate them in the spark_context.
    # That way we are not dependent on the entire test set to run successfully and can
    # capture partial results.
    from pyspark.accumulators import AccumulatorParam  # type: ignore

    class ListAccumulatorParam(AccumulatorParam):  # type: ignore
        def zero(self, value: Any) -> list:
            return []

        def addInPlace(self, listvar: list, newvalue: Any) -> list:
            listvar.append(newvalue)
            return listvar

    test_results = spark_context.accumulator([], ListAccumulatorParam())  # type: ignore

    def monitor_fail_count(stop_event: threading.Event) -> None:
        while fail_count.value < g_max_num_test_failures and not stop_event.is_set():
            time.sleep(5)

        if fail_count.value >= g_max_num_test_failures:
            cancel_requested.set()
            if shares_context:
                # Check whether the job group was assigned successfully. An unknown group is an
                # empty list, not an error, so the result has to be looked at - see the note on
                # pinned-thread mode above for what makes it empty.
                try:
                    group_job_ids = list(
                        spark_context.statusTracker().getJobIdsForGroup(job_group))  # type: ignore
                except Exception:
                    logging.exception("Could not list the jobs of group %s", job_group)
                    group_job_ids = []
                if group_job_ids:
                    # Cancel only this job's group so one job hitting the limit does not cancel the
                    # other one sharing this context.
                    logging.info("Stopping job group %s for application %s",
                                 job_group, spark_context.applicationId)  # type: ignore
                    spark_context.cancelJobGroup(job_group)  # type: ignore
                    return
                logging.warning(
                    "Spark reports no jobs in group %s, so job groups are not being applied - "
                    "pinned-thread mode is most likely off. Cancelling all jobs instead, which "
                    "also stops the failed tests on the baseline.", job_group)

            logging.info("Stopping all jobs for application %s",
                         spark_context.applicationId)  # type: ignore
            spark_context.cancelAllJobs()  # type: ignore

    fail_count = spark_context.accumulator(0)  # type: ignore
    counter_stop = threading.Event()
    cancel_requested = threading.Event()
    # The failure limit exists to stop a job whose failures mean something has gone wrong.
    # The failed tests on the baseline are the opposite: they are tests already known to fail on the
    # diff, and how many of them also fail on the base commit is the measurement. Their job runs
    # without that limit - stop_on_failure_limit=False - so a broken base commit cannot truncate
    # the very sample that shows it. Its size needs no limit either: it is bounded by
    # REPEAT_FAILURE_LIMIT x baseline_repetitions.
    counter_thread = None
    if stop_on_failure_limit:
        counter_thread = threading.Thread(target=monitor_fail_count, args=(counter_stop,))
        counter_thread.daemon = True

    # Always named, even when this job has the context to itself: it is what separates the main
    # run's log title from the failed-test re-run's, which were identical before the groups existed.
    log_heading("Test Job Beginning: {}".format(job_group))
    test_phase_start_time = time.time()

    # Randomize test order to avoid any kind of skew.
    random.shuffle(test_descriptors)
    # One element, and so one Spark task, per list of test attempts to run in sequence on one
    # executor: a single attempt unless the job is packed.
    spark_tasks = plan_spark_tasks(test_descriptors, job_group, shares_context)
    random.shuffle(spark_tasks)
    test_names_rdd = spark_context.parallelize(  # type: ignore
            [[test_descriptor.descriptor_str for test_descriptor in spark_task]
             for spark_task in spark_tasks],
            numSlices=len(spark_tasks))

    try:
        if counter_thread is not None:
            counter_thread.start()
        # We are not passing in fail_count or test_results values, just references to
        # the accumulator objects. conf rides along in the closure: it is pickled with this
        # lambda and unpickled in each task, so every task gets its own copy of this job's
        # tree config.
        job_log_prefix = f"[{job_group}] " if shares_context else ''
        run_spark_action(lambda: test_names_rdd.map(
            lambda test_names: run_spark_task(test_names, fail_count, test_results, rerun,
                                              conf, env_vars, job_log_prefix)
        ).collect(), job_group, cancel_requested)

    finally:
        counter_stop.set()
        if counter_thread is not None:
            counter_thread.join(timeout=THREAD_JOIN_TIMEOUT_SEC)

    # Each task (or executor?) adds a list of results, so we need to flatten to single list.
    results = []
    for rlist in test_results.value:
        results.extend(rlist)
    logging.info("Job %s: worker time %s", job_group,
                 json.dumps(summarize_worker_time(results), sort_keys=True))
    return results


# Packs conf's tree for the workers, checksums the archive, and leaves that checksum beside the
# tree: this host may run an executor too, and the sentinel is what tells a worker the tree
# already in place is the one it needs, so it can skip re-extracting.
def create_archive_and_record_checksum(
        conf: yb_dist_tests.TestConfig, mvn_local_repo: str) -> None:
    yb_dist_tests.create_archive_for_workers(conf=conf, mvn_local_repo=mvn_local_repo)
    yb_dist_tests.compute_archive_sha256sum(conf=conf)
    assert conf.archive_sha256sum is not None
    with open(os.path.join(conf.yb_src_root, ARCHIVE_SHA_FILE_NAME), 'w') as archive_sha_file:
        archive_sha_file.write(conf.archive_sha256sum)


# What a build recorded in a file of its build root, or None if it has no such file or the file
# cannot be read. recorded_files stands in for the build root when the tree is not on this host
# (TestConfig.recorded_files).
def read_build_root_file(
        build_root: str, file_name: str,
        recorded_files: Optional[Dict[str, str]]) -> Optional[str]:
    if recorded_files is not None:
        contents = recorded_files.get(file_name)
        return None if contents is None else contents.strip()
    file_path = os.path.join(build_root, file_name)
    if not os.path.exists(file_path):
        return None
    try:
        with open(file_path) as build_root_file:
            return build_root_file.read().strip()
    except (OSError, UnicodeDecodeError):
        # UnicodeDecodeError too: a truncated or binary record is as unusable as one we cannot read,
        # and it is a ValueError, so it would otherwise escape this handler.
        logging.exception("Could not read %s", file_path)
        return None


# The Maven local repo that the build in build_root actually used, as that build recorded it.
# Preferred over guessing, since we did not configure that build.
#
# Fall back to where yb-jenkins-build.sh points it so the caller reaches the archive step and its
# validate_mvn_local_repo warnings, rather than failing here on a missing file.
def get_mvn_local_repo(
        build_root: str, recorded_files: Optional[Dict[str, str]] = None) -> str:
    mvn_repo_file_path = os.path.join(build_root, MVN_REPO_FILE_NAME)
    default_mvn_local_repo = os.path.join(build_root, 'm2_repository')
    recorded_mvn_local_repo = read_build_root_file(build_root, MVN_REPO_FILE_NAME, recorded_files)
    if recorded_mvn_local_repo is None:
        logging.warning(
            "No usable Maven repo record at %s (none if the build skipped its Java build); "
            "assuming %s",
            mvn_repo_file_path, default_mvn_local_repo)
        return default_mvn_local_repo
    if not recorded_mvn_local_repo:
        logging.warning("Maven repo record %s is empty; assuming %s",
                        mvn_repo_file_path, default_mvn_local_repo)
        return default_mvn_local_repo

    logging.info("Maven local repo recorded by the build in %s: %s",
                 mvn_repo_file_path, recorded_mvn_local_repo)
    return recorded_mvn_local_repo


MVN_REPO_FILE_NAME = 'mvn_repo'

# The env vars naming the thirdparty a build used - where it sits and where it came from - and the
# file each build records the value in.
#
# The URLs belong here with the directory, though not because they drive the download: the build
# root carries its own thirdparty_url.txt to the worker, and that is what asks for one. They are
# here because find_or_download_thirdparty compares any URL it is given against that record and
# calls fatal on a mismatch, so the diff's URLs must not be left in place beside the baseline's.
#
# The LLVM and GCC toolchains are not here, though their builds record the same pair of files.
# Nothing on a worker fetches a toolchain - detect_llvm_toolchain never downloads, and
# download_toolchain skips the toolchain whose directory is already set, which the diff's always is
# - so naming the baseline's would leave a path nothing brings there. It is also not needed: what
# the tests read from a toolchain is llvm-symbolizer, and that is looked up under YB_THIRDPARTY_DIR
# first, which this does point at the baseline's.
THIRDPARTY_ENV_VARS = {
    'YB_THIRDPARTY_DIR': 'thirdparty_path.txt',
    'YB_THIRDPARTY_URL': 'thirdparty_url.txt',
    'YB_THIRDPARTY_CHECKSUM_URL': 'thirdparty_checksum_url.txt',
}


# The thirdparty the build in build_root used, as that build recorded it. Only what it recorded: a
# build that had its thirdparty locally writes no URL to download it by.
#
# Reads the records directly rather than through build_paths.BuildPaths, which requires the recorded
# directory to exist here - it need not, for a tree built on another host. These values are for the
# Spark worker, and it downloads what it does not already have: thirdparty lives under a fixed
# /opt/yb-build parent, so a path recorded on the build host names the same place on the worker,
# and download_and_extract_archive leaves an existing one alone.
def get_thirdparty_env_vars(
        build_root: str, recorded_files: Optional[Dict[str, str]] = None) -> Dict[str, str]:
    thirdparty_env_vars: Dict[str, str] = {}
    for env_var_name, record_file_name in THIRDPARTY_ENV_VARS.items():
        recorded_value = read_build_root_file(build_root, record_file_name, recorded_files)
        if recorded_value:
            thirdparty_env_vars[env_var_name] = recorded_value
    return thirdparty_env_vars


# Records the outcome of running the failed tests on the baseline, for the Jenkins pipeline to
# pick up. The pipeline cannot see most of these cases itself: whether anything failed, how much,
# and whether the baseline work was skipped are all decided here, after the main run.
def write_baseline_status(status_file: Optional[str], status: str) -> None:
    logging.info("Baseline test run: status %s", status)
    if not status_file:
        return
    try:
        with open(status_file, 'w') as status_file_obj:
            status_file_obj.write(status + '\n')
    except OSError:
        # Reporting only - never fail a run over.
        logging.exception("Could not write the baseline status file %s", status_file)


# Drops tests already run on this baseline commit and lane: a test is run on the baseline once per
# (base commit, lane), not once per diff, and the samples pool across those diffs.
#
# Queried at re-run time, not passed in by the pipeline: peers on this base commit may still be
# running their failed tests on it during our main test suite run, so a set collected before that
# could already be stale.
#
# "Already run" means this test's latest execution on this base commit produced a result, not that
# the sample is complete: peer diff's test job that crashed in the middle leaves a short one no
# later diff adds to, since they all read the same answer here. Phase 3 has to count what it finds
# rather than assume N.
#
# Best-effort - on a CSI failure we run every test that failed this run, including any a peer
# already covered: lost cluster time but still correct.
def filter_already_run_on_baseline(
        test_descriptors: List[yb_dist_tests.TestDescriptor],
        baseline_commit_id: Optional[str]) -> List[yb_dist_tests.TestDescriptor]:
    if not baseline_commit_id:
        return test_descriptors
    try:
        # The lane, matching the attributes the pipeline puts on the baseline launch.
        already_run = csi_report.test_ids_in_launches(
            'launch_type:baseline_test_run,commit_id:{},platform:{},compiler:{},bldtype:{}'.format(
                baseline_commit_id,
                os.environ.get('YB_BUILD_PLATFORM', ''),
                os.environ.get('YB_COMPILER_TYPE', ''),
                os.environ.get('BUILD_TYPE', '')))
    except Exception:
        logging.exception(
            "Could not look up tests already run on the baseline; running all of them")
        return test_descriptors
    if not already_run:
        return test_descriptors
    # uniqueId in CSI is descriptor_str_without_attempt_index (see csi_report.create_test), so
    # compare on that rather than on descriptor_str.
    remaining = [d for d in test_descriptors
                 if d.descriptor_str_without_attempt_index not in already_run]
    logging.info("Baseline test run: %d of %d already run by peer diffs, %d left",
                 len(test_descriptors) - len(remaining), len(test_descriptors), len(remaining))
    return remaining


# Builds the baseline tree's conf, and packs its spark worker archive if needed. Returns the conf,
# so a caller that catches a failure here simply has no baseline conf and skips the baseline work,
# rather than seeing a half-prepared one.
#
# The baseline tree travels the same way the diff's does. Without archives the workers are
# expected to already see it at its own path - the same assumption the diff tree relies on, and
# one that path-identical extraction satisfies for a shared filesystem or a local worker.
#
# Runs once during setup, before the Spark context exists, so the driver does not hold an idle
# context while tar runs.
def prepare_baseline_conf_and_archive(
        baseline_build_root: str, send_archive_to_workers: bool,
        archive_storage_prefix: Optional[str] = None) -> yb_dist_tests.TestConfig:
    conf = yb_dist_tests.make_conf_for_build_root(
        baseline_build_root, send_archive_to_workers,
        yb_dist_tests.BASELINE_ARCHIVE_FOR_WORKERS_NAME)

    if send_archive_to_workers:
        # Include the baseline tree's own Maven repo, as its build recorded it.
        create_archive_and_record_checksum(conf, get_mvn_local_repo(conf.build_root))
        publish_archive_to_storage(conf, archive_storage_prefix)

    return conf


class BaselineSkipped(Exception):
    """The failed tests cannot run on the baseline. status is what to report for it."""
    def __init__(self, status: str, reason: str) -> None:
        super().__init__(reason)
        self.status = status


# Raises ValueError unless workers may put the baseline tree of build_root in place, which removes
# whatever is there. This is against a wrong or damaged record, and not a security boundary: whoever
# can write the record can also name the archive that the workers run binaries from.
def check_baseline_build_root(build_root: Any, diff_yb_src_root: str) -> None:
    if not isinstance(build_root, str) or not re.fullmatch(r'/[A-Za-z0-9._/@+=-]+', build_root):
        raise ValueError("not a valid path: %r" % (build_root,))
    if os.path.normpath(build_root) != build_root:
        raise ValueError("not a normalized path: %s" % build_root)
    yb_src_root = os.path.dirname(os.path.dirname(build_root))
    if os.path.basename(yb_src_root) != os.path.basename(diff_yb_src_root):
        raise ValueError("%s is not a source tree named like ours, %s" % (
            yb_src_root, diff_yb_src_root))
    if os.path.commonpath([yb_src_root, diff_yb_src_root]) in (yb_src_root, diff_yb_src_root):
        raise ValueError("%s overlaps our own tree %s" % (yb_src_root, diff_yb_src_root))


# Builds the baseline tree's conf from the record its build uploaded, for workers that download the
# worker archive which that build made. The tree itself never comes to this host. Raises
# BaselineSkipped if the build is not there (yet) or its record is not usable.
#
# Called right before the failed tests run on the baseline: the baseline build is started together
# with the diff's own, and has the whole main run to finish.
#
# The record is a JSON object with:
#   format          BASELINE_RECORD_FORMAT
#   archive_url     gs:// or s3:// URL of the worker archive, in the cloud of the Spark cluster
#   archive_sha256  its checksum
#   build_root      where the build was made, and so where the workers put it
#   files           contents of the build root's files that we read (get_mvn_local_repo and
#                   get_thirdparty_env_vars), by file name, without those the build does not have
def make_baseline_conf_from_record(
        record_url: str, diff_conf: yb_dist_tests.TestConfig) -> yb_dist_tests.TestConfig:
    try:
        record_text = read_storage_object(record_url)
    except IOError as error:
        # Not reported as a build that is not ready: we could not tell. S3 says access denied for a
        # missing object too, unless this host may list the bucket.
        raise BaselineSkipped('skip-baseline-build-unreadable', str(error))
    if record_text is None:
        raise BaselineSkipped('skip-no-baseline-build', "no record at %s" % record_url)
    try:
        record = json.loads(record_text)
        if record['format'] != BASELINE_RECORD_FORMAT:
            raise ValueError("unknown format %r" % (record['format'],))
        archive_url = record['archive_url']
        parse_storage_url(archive_url)
        archive_sha256 = record['archive_sha256']
        yb_dist_tests.validate_sha256sum(archive_sha256)
        build_root = record['build_root']
        files = record['files']
        if not isinstance(files, dict) or not all(isinstance(v, str) for v in files.values()):
            raise ValueError("files is not a map of file names to contents")
        # Without it the tests would run with the diff's thirdparty. Every build that makes a worker
        # archive has this file (create_archive_for_workers).
        if not get_thirdparty_env_vars(build_root, files).get('YB_THIRDPARTY_DIR'):
            raise ValueError("no thirdparty directory in files")
    except (AttributeError, KeyError, TypeError, ValueError) as error:
        raise BaselineSkipped('skip-bad-baseline-record', "unusable record %s: %r" % (
            record_url, error))
    try:
        check_baseline_build_root(build_root, diff_conf.yb_src_root)
        conf = yb_dist_tests.make_conf_for_build_root(
            build_root, True, yb_dist_tests.BASELINE_ARCHIVE_FOR_WORKERS_NAME)
        # It resolves symlinks on this host. The workers would then use a path that was not checked,
        # and not the one the build was made at.
        if conf.build_root != build_root:
            raise ValueError("%s is %s on this host" % (build_root, conf.build_root))
    except ValueError as error:
        raise BaselineSkipped('skip-wrong-baseline-path', "build root in %s: %s" % (
            record_url, error))
    # The bucket deletes old objects, and the archive is older than its record.
    try:
        archive_age_sec = get_storage_object_age_sec(archive_url)
    except IOError as error:
        raise BaselineSkipped('skip-baseline-build-unreadable', str(error))
    if archive_age_sec is None or archive_age_sec > BASELINE_ARCHIVE_MAX_AGE_SEC:
        raise BaselineSkipped('skip-no-baseline-build', "no archive at %s, or it is about to be "
                              "deleted (age: %s sec)" % (archive_url, archive_age_sec))
    conf.archive_storage_url = archive_url
    conf.archive_sha256sum = archive_sha256
    conf.recorded_files = files
    conf.check_build_runs = True
    return conf


# Whether the pipeline asked for the failed tests to run on the baseline.
def baseline_requested(args: Any) -> bool:
    return bool(args.baseline_build_root or args.baseline_build_record)


# Decides what of the failed tests runs on the baseline, once they are known. Returns the baseline
# tree's conf, None if nothing runs on it, and the tests to run. baseline_conf is the conf made
# during setup, if it was. Reports the reason when it decides against the baseline.
def plan_baseline_rerun(
        failed_test_descriptors: List[yb_dist_tests.TestDescriptor],
        conf: yb_dist_tests.TestConfig,
        baseline_conf: Optional[yb_dist_tests.TestConfig],
        args: Any) -> Tuple[Optional[yb_dist_tests.TestConfig],
                            List[yb_dist_tests.TestDescriptor]]:
    if baseline_conf is None and not args.baseline_build_record:
        return None, failed_test_descriptors
    # Before looking for the baseline build: what peer diffs already ran needs none.
    baseline_test_descriptors = filter_already_run_on_baseline(
        failed_test_descriptors, args.baseline_commit_id)
    if not baseline_test_descriptors:
        # Every failed test was already run on this baseline by a peer diff.
        write_baseline_status(args.baseline_status_file, 'skip-already-run-on-baseline')
        return None, baseline_test_descriptors
    if baseline_conf is None:
        try:
            baseline_conf = make_baseline_conf_from_record(args.baseline_build_record, conf)
            logging.info("Baseline test run: enabled; workers download the baseline archive from "
                         "%s", baseline_conf.archive_storage_url)
        except BaselineSkipped as skipped:
            logging.warning("Not running the failed tests on the baseline: %s", skipped)
            write_baseline_status(args.baseline_status_file, skipped.status)
        except Exception:
            # Best-effort like the rest of the baseline work: the diff's re-runs go ahead.
            logging.exception("Could not prepare the baseline build from its record %s; not "
                              "running the failed tests on it", args.baseline_build_record)
            write_baseline_status(args.baseline_status_file, 'skip-prepare-failed')
    return baseline_conf, baseline_test_descriptors


# Re-run the failed tests on diff and baseline build as two jobs in this same SparkContext:
# two Spark jobs on separate threads, each with its own tree conf, CSI env, and job group.
# Returns the diff re-run results, baseline results go to CSI (the baseline launch) and are
# otherwise only logged. Baseline failure never fails the run.
#
# Keyword-only on purpose to avoid mixing configs.
def rerun_failed_tests_on_diff_and_baseline(
        *,
        diff_rerun_descriptors: List[yb_dist_tests.TestDescriptor],
        baseline_test_descriptors: List[yb_dist_tests.TestDescriptor],
        conf: yb_dist_tests.TestConfig,
        baseline_conf: yb_dist_tests.TestConfig,
        env_vars: Dict[str, str],
        args: Any) -> List[yb_dist_tests.TestResult]:
    from concurrent.futures import ThreadPoolExecutor

    # main() refuses to run on the baseline without it, and we only get here with a baseline conf.
    assert args.baseline_csi_launch, (
        "the failed tests on the baseline have no CSI launch to report to")

    # Baseline env: report to the commit-scoped baseline launch, whose UUID the pipeline created and
    # passed; launch_qid resolves its numeric id below. Both jobs start from the caller's env, so
    # this path forwards it the same way the single-job path does.
    baseline_env_vars = dict(env_vars)
    # The baseline-commit-scoped launch the failed tests on the baseline report to.
    baseline_env_vars['YB_CSI_LID'] = args.baseline_csi_launch
    baseline_env_vars['YB_CSI_REPS'] = str(args.baseline_repetitions)
    # Point at the baseline tree's own repo, the one packed into its worker archive.
    baseline_env_vars['YB_MVN_LOCAL_REPO'] = get_mvn_local_repo(
        baseline_conf.build_root, baseline_conf.recorded_files)
    # Same for the thirdparty: propagate_env_vars() picked up the diff's from our environment, and
    # on the worker find_or_download_thirdparty stops at the variable once it is set, without ever
    # looking at the build root's own record. The two trees usually share it, but a diff that bumps
    # thirdparty is exactly the one whose baseline sample must not be taken under the diff's - its
    # baseline binaries were linked against the baseline's thirdparty, not ours.
    #
    # Overwritten, never deleted: a Spark worker is reused across tasks and set_env_on_spark_worker
    # only assigns, so dropping a key leaves the previous task's value in place on the worker.
    baseline_thirdparty = get_thirdparty_env_vars(
        baseline_conf.build_root, baseline_conf.recorded_files)
    for thirdparty_env_var_name in THIRDPARTY_ENV_VARS:
        if thirdparty_env_var_name in baseline_thirdparty:
            baseline_env_vars[thirdparty_env_var_name] = baseline_thirdparty[
                thirdparty_env_var_name]
        elif thirdparty_env_var_name in baseline_env_vars:
            # A build that did not download its thirdparty records no URL to download it by,
            # while a diff's build that did puts one in our environment for both jobs. A worker
            # missing the baseline directory would then fetch the diff's archive and stop at
            # download_thirdparty's own check, which refuses to move an already-set
            # YB_THIRDPARTY_DIR.
            logging.warning(
                "The baseline build in %s recorded no %s, so its tests take the diff tree's "
                "value %s and fail in find_or_download_thirdparty on every worker that does not "
                "already have the baseline thirdparty", baseline_conf.build_root,
                thirdparty_env_var_name, baseline_env_vars[thirdparty_env_var_name])
    # Say which thirdparty the sample was taken under. The build log is the only place anyone can
    # see it: the per-test logs live in the baseline tree, and the pipeline drops that tree once the
    # run ends. Logged even when the two trees agree, which is the usual case - the run that matters
    # is a diff that bumped thirdparty, and there this line records that each job used its own.
    diff_thirdparty_dir = env_vars.get('YB_THIRDPARTY_DIR', '')
    baseline_thirdparty_dir = baseline_env_vars.get('YB_THIRDPARTY_DIR', '')
    if baseline_thirdparty_dir == diff_thirdparty_dir:
        logging.info("Baseline test run: thirdparty %s, the same as the diff's",
                     baseline_thirdparty_dir)
    else:
        logging.info("Baseline test run: thirdparty %s, where the diff's is %s",
                     baseline_thirdparty_dir, diff_thirdparty_dir)
    failed_test_count_by_language: Dict[str, int] = defaultdict(int)
    for d in baseline_test_descriptors:
        failed_test_count_by_language[d.language] += 1
    # The failed-tests-on-baseline job reports to CSI and is pointless without it, but it must not
    # take the diff's re-runs down with it: those decide the build result. So a failure here - CSI
    # unreachable, a launch that cannot be resolved, or a suite CSI refuses - drops that job and
    # leaves the re-run to run alone.
    baseline_suites: Dict[str, str] = {}

    def close_baseline_suites() -> None:
        """Reporting only, and never worth failing the run over."""
        try:
            for suite_var in baseline_suites.values():
                csi_report.close_item(suite_var, time.time(), '', [],
                                      launch=args.baseline_csi_launch)
        except Exception:
            logging.exception("Could not close the CSI suites of the failed tests on the baseline")

    def rerun_on_diff_only(status: str) -> List[yb_dist_tests.TestResult]:
        """Record why the baseline job was dropped, and run the diff's re-runs by themselves."""
        # A suite created before the one that failed would otherwise stay IN_PROGRESS in the launch,
        # which is shared with every peer diff on this base commit and lane.
        close_baseline_suites()
        write_baseline_status(args.baseline_status_file, status)
        return run_tests_job(diff_rerun_descriptors, rerun=True, conf=conf,
                             env_vars=env_vars,
                             job_group=FAILED_TESTS_ON_DIFF_JOB_GROUP, shares_context=False)

    try:
        # The launch's numeric id. create_suite needs it to find a per-language suite a peer diff
        # may already have created in this launch.
        baseline_qid = csi_report.launch_qid(launch=args.baseline_csi_launch)
        # An unresolvable launch is not a CSI outage: launch_qid logs and returns '' rather than
        # throwing an error, and create_suite then succeeds against that same uuid - so without
        # this the run reports `done` over a sample no query will ever find.
        if csi_report.configured() and not baseline_qid:
            logging.error(
                "CSI could not resolve the baseline launch %s, so the failed tests on the baseline "
                "would report nowhere; re-running the failed tests on the diff only",
                args.baseline_csi_launch)
            return rerun_on_diff_only('skip-csi-setup-failed')
        baseline_env_vars['YB_CSI_QID'] = baseline_qid
        # A CSI suite is per language, and named after it - same as the main run's YB_CSI_<language>
        # suites. Each holds num_tests * baseline_repetitions items once the job reports.
        # parent='' keeps them at the launch's top level.
        for language, num_tests in failed_test_count_by_language.items():
            (csi_var_name, csi_var_value) = csi_report.create_suite(
                qid=baseline_qid, suite_name=language, parent='', method='Requested',
                planned=num_tests, reps=args.baseline_repetitions, time_sec=time.time(),
                launch=args.baseline_csi_launch)
            baseline_suites[language] = csi_var_value
            baseline_env_vars[csi_var_name] = csi_var_value
    except Exception:
        logging.exception("Could not set up the CSI suites for the failed tests on the baseline; "
                          "re-running the failed tests on the diff only")
        return rerun_on_diff_only('skip-csi-setup-failed')

    # Failed create_suite returns an empty id instead of raising, and the workers then report
    # nothing - the sample would record nothing yet still read 'done'. All-or-nothing: a
    # half-recorded launch would make the next attempt's dedup skip what it did record.
    if csi_report.configured() and not all(baseline_suites.values()):
        logging.error(
            "CSI accepted no suite for %s, so the failed tests on the baseline would report "
            "nothing; re-running the failed tests on the diff only",
            ', '.join(sorted(language for language, suite_id in baseline_suites.items()
                             if not suite_id)))
        return rerun_on_diff_only('skip-csi-setup-failed')

    baseline_descriptors = [
        d.with_attempt_index(i)
        for d in baseline_test_descriptors
        for i in range(1, args.baseline_repetitions + 1)
    ]

    if args.baseline_test_list_file:
        logging.info("Writing the list of tests to run on the baseline to '%s'",
                     args.baseline_test_list_file)
        try:
            with open(args.baseline_test_list_file, 'w') as test_list_file:
                for d in baseline_test_descriptors:
                    test_list_file.write(d.descriptor_str_without_attempt_index + '\n')
        except OSError:
            # Reporting only - never worth failing a run over.
            logging.exception("Could not write %s", args.baseline_test_list_file)

    logging.info("Concurrent phase: diff re-runs=%d tasks, failed tests on baseline=%d tasks",
                 len(diff_rerun_descriptors), len(baseline_descriptors))

    baseline_results: List[yb_dist_tests.TestResult] = []
    try:
        with ThreadPoolExecutor(max_workers=2) as executor:
            # Diff first (FIFO priority); short head start is the simple submit-ordering barrier -
            # run_tests_job blocks on collect(), so we can't signal "submitted" precisely without a
            # callback through it. Each job runs in its own group so the cancelJobGroup from its
            # monitor_fail_count cancels only itself.
            diff_future = executor.submit(
                run_tests_job, diff_rerun_descriptors, True, conf,
                env_vars, FAILED_TESTS_ON_DIFF_JOB_GROUP, True)
            time.sleep(BASELINE_SUBMIT_ORDER_DELAY_SEC)
            baseline_future = executor.submit(
                run_tests_job, baseline_descriptors, False, baseline_conf, baseline_env_vars,
                FAILED_TESTS_ON_BASELINE_JOB_GROUP, True, False)

            try:
                diff_results = diff_future.result()
            finally:
                # Collect the baseline job even when the diff raises. Leaving the executor waits for
                # it either way, and its suites still have to be closed in a launch shared with peer
                # diffs, so skipping this would leave them IN_PROGRESS there.
                try:
                    baseline_results = baseline_future.result()
                except Exception:
                    logging.exception(
                        "Baseline test run: job failed (best-effort; ignored)")
    finally:
        # In a finally for the same reason: a diff job that raises still leaves a baseline sample
        # to account for, and an absent status file reads as no-status-from-test-runner, which the
        # pipeline treats as a bug in this script rather than as a recorded outcome.
        unrunnable_results = [r for r in baseline_results if r.build_unrunnable]
        baseline_results = [r for r in baseline_results if not r.build_unrunnable]
        if unrunnable_results:
            logging.warning(
                "Baseline test run: %d of %d test attempts not run, could not set up or run the "
                "baseline build on: %s",
                len(unrunnable_results), len(baseline_descriptors),
                ', '.join(sorted(set(str(r.worker_host) for r in unrunnable_results))))
        baseline_failed = sum(1 for r in baseline_results if r.exit_code != 0)
        logging.info(
            "Baseline test run: %d/%d task results collected, %d failed on the baseline",
            len(baseline_results), len(baseline_descriptors), baseline_failed)
        close_baseline_suites()

        # Failures here are what we came for, so they are not an error status. What the pipeline
        # needs to know is how complete the sample is: a short count means tasks were lost
        # (cancelled on reaching the failure limit, executor loss, a worker the baseline build does
        # not run on), so how often the test fails on
        # the baseline rests on fewer repetitions than were asked for.
        if not baseline_results and unrunnable_results:
            write_baseline_status(
                args.baseline_status_file,
                'skip-baseline-unrunnable-{}'.format(unrunnable_results[0].exit_code))
        elif not baseline_results:
            write_baseline_status(args.baseline_status_file, 'failed-no-results')
        elif len(baseline_results) < len(baseline_descriptors):
            write_baseline_status(
                args.baseline_status_file,
                'done-partial-{}-of-{}'.format(len(baseline_results), len(baseline_descriptors)))
        else:
            write_baseline_status(args.baseline_status_file, 'done')

    return diff_results


# Test-only fault injection, to exercise the re-submission / context-recovery path without waiting
# for a real autoscaling accident. Applies to any job routed through run_tests_job_with_resubmits
# (the initial test job as well as the failed-test re-run job). Both hooks are gated by
# environment variables and default to off, so production runs are unaffected. On the FIRST
# submission only:
#   YB_TEST_SUBMIT_DROP_RESULTS=<n>  discard the last <n> results, so those attempts look lost and
#                                    must be re-submitted (exercises the pending/re-submit path).
#   YB_TEST_SUBMIT_STOP_CONTEXT=1    stop the Spark context afterwards, so the next iteration has
#                                    to re-create it (exercises restart_spark_context end to end).
# Combine both (drop some results AND stop the context) to drive a full lost-application recovery:
# the dropped attempts are re-submitted on a freshly re-created context.
def maybe_inject_submit_fault(
        submit_index: int,
        results: List[yb_dist_tests.TestResult]) -> List[yb_dist_tests.TestResult]:
    if submit_index != 1:
        return results
    drop = int(os.environ.get('YB_TEST_SUBMIT_DROP_RESULTS', '0'))
    if drop > 0 and results:
        keep = max(0, len(results) - drop)
        logging.warning("TEST FAULT (YB_TEST_SUBMIT_DROP_RESULTS): discarding %d of %d results "
                        "from submission %d", len(results) - keep, len(results), submit_index)
        results = results[:keep]
    if os.environ.get('YB_TEST_SUBMIT_STOP_CONTEXT') == '1' and spark_context is not None:
        logging.warning("TEST FAULT (YB_TEST_SUBMIT_STOP_CONTEXT): stopping the Spark context "
                        "after submission %d to force a re-creation", submit_index)
        try:
            spark_context.stop()
        except Exception:
            logging.exception("TEST FAULT: error stopping the Spark context")
    return results


# Run tests on Spark, re-submitting the job for test attempts that did not produce a result,
# e.g. because the Spark application was lost while autoscaled workers were shutting down.
# This is executed on the main Spark driver.
# baseline_conf turns each submission into the two-job concurrent phase (diff re-runs plus the
# failed tests on the baseline) instead of a single job. That job therefore sits inside the
# re-submission loop: losing the Spark application re-submits both jobs, and the baseline tests are
# run again from scratch on the new context, since a job dies with the context it ran on.
def run_tests_job_with_resubmits(
        test_descriptors: List[yb_dist_tests.TestDescriptor],
        rerun: bool,
        conf: yb_dist_tests.TestConfig,
        env_vars: Dict[str, str],
        # Keyword-only, to avoid mixing configs.
        *,
        baseline_conf: Optional[yb_dist_tests.TestConfig] = None,
        baseline_test_descriptors: Optional[List[yb_dist_tests.TestDescriptor]] = None,
        args: Any = None,
        job_group: Optional[str] = None) -> List[yb_dist_tests.TestResult]:
    all_results: List[yb_dist_tests.TestResult] = []
    # The initial run has its own group; the re-run phase and the concurrent phase both run the
    # diff's tests under the failed-tests group. This is also the group whose threshold
    # cancellation ends re-submission below - a cancelled baseline job never does. A caller with
    # a job of its own (the new-test repetitions) names its group.
    if job_group is None:
        job_group = FAILED_TESTS_ON_DIFF_JOB_GROUP if rerun else ALL_TESTS_ON_DIFF_JOB_GROUP
    # descriptor_str includes the attempt index, so it uniquely identifies a test attempt.
    pending = list(test_descriptors)
    for submit_index in range(1, SPARK_JOB_MAX_SUBMITS + 1):
        if submit_index > 1:
            logging.info(
                "Re-submitting the job for %d test attempts with missing results "
                "(submission %d of at most %d)",
                len(pending), submit_index, SPARK_JOB_MAX_SUBMITS)
        try:
            if spark_context_is_stopped():
                restart_spark_context(conf)
            if baseline_conf is not None:
                assert baseline_test_descriptors is not None
                # Returns the diff re-run results; the baseline results go to CSI. The full
                # baseline set is run on every submission - the previous attempt's results went
                # down with the lost application.
                results = rerun_failed_tests_on_diff_and_baseline(
                    diff_rerun_descriptors=pending,
                    baseline_test_descriptors=baseline_test_descriptors,
                    conf=conf,
                    baseline_conf=baseline_conf,
                    env_vars=env_vars,
                    args=args)
            else:
                results = run_tests_job(pending, rerun=rerun, conf=conf,
                                        env_vars=env_vars,
                                        job_group=job_group,
                                        shares_context=False)
        except Exception as e:
            # Retry this submission only if it failed because the Spark application was lost or
            # due to another transient Spark error. In case of a genuine bug don't retry and
            # re-raise the exception.
            if not (isinstance(e, spark_bridge_error_types()) or spark_context_is_stopped()):
                raise
            logging.exception("Submission %d could not run on Spark (%s), re-creating the "
                              "context and re-submitting", submit_index,
                              type(e).__name__)
            results = []
        results = maybe_inject_submit_fault(submit_index, results)
        all_results.extend(results)
        if job_group in g_cancelled_job_groups:
            logging.info("Not re-submitting remaining test attempts: the Spark job was cancelled "
                         "after reaching the test failure threshold")
            break
        completed = set(result.test_descriptor.descriptor_str for result in results)
        pending = [td for td in pending if td.descriptor_str not in completed]
        if not pending:
            break
        logging.warning("Spark job did not produce results for %d of %d test attempts",
                        len(pending), len(test_descriptors))
    return all_results


def report_skipped_test(test_descriptor: yb_dist_tests.TestDescriptor) -> None:
    suite_var_name = 'YB_CSI_' + test_descriptor.language
    skip_time = time.time()
    os.environ[suite_var_name] = propagated_env_vars[suite_var_name]
    csi_id, _ = csi_report.create_test(test_descriptor, skip_time, 0, rerun=False)
    csi_report.close_item(csi_id, skip_time, 'skipped', ['muted'],
                          launch=csi_report.env_launch())


# Run the tests this lane has never run before some more times, to find the ones that are flaky
# from birth. A test that is flaky from the day it lands has no healthy history to be compared
# against later, so its first failure cannot be told from a regression, and the lanes where that is
# most likely (tsan, aarch64, mac) never see a change before it lands. One pass of the lane gives
# each new test a single sample; this gives it --new_test_repetitions of them, cheaply, because the
# build is already on the workers. The extra runs go out as one more Spark job after the main pass
# (its tasks in parallel, as the fail repetitions' are).
#
# Only tests that PASSED the main pass are repeated: a new test that failed already gets
# --fail_repetitions re-runs, one that skipped itself ran nothing, and repeating only the passing
# ones is what lets a consumer read retry_kind=new_test_repetition on an item as "the first
# attempt passed" (csi_report.py).
#
# Deliberately nothing here can fail the build. The repetitions are evidence, not a gate: their
# failures do not touch the exit code, and any error in this function is logged and dropped, so a
# lane that would have passed still passes.
#
# "Has not run before" is answered by the pipeline, not by this process: csi/lib.groovy in
# jenkins-helpers reads the previous launch of the lane from CSI (the same name and version
# attribute, completed, every planned test reported) and writes its tests' uniqueIds, one per
# line, to a file the build passes here as --known_test_list, the way rerun_list.txt reaches
# --test_list. No file means no comparable previous launch (or an older pipeline), and nothing is
# repeated. Every CSI read for this feature lives in the pipeline, beside the other reads of launch
# history; the harness only writes to CSI, as it always has.
#
# main_pass_cancelled is whether the main pass's Spark job group was cancelled, read right after
# that pass: the re-run jobs that follow keep their own groups in the same set.
def run_new_test_repetitions(args: argparse.Namespace,
                             conf: yb_dist_tests.TestConfig,
                             results: List[yb_dist_tests.TestResult],
                             env_vars: Dict[str, str],
                             main_pass_cancelled: bool) -> None:
    reps = args.new_test_repetitions
    if reps <= 1:
        return
    if (args.num_repetitions > 1 or args.test_list or args.ignore_list or args.max_tests or
            args.test_filter_re or args.test_conf):
        # Every one of these means this run is not the lane's own full pass over its own test
        # list, so "the tests it did not run before" is not a question this run can answer.
        logging.info("New-test repetitions: skipped, this is not a full run of the lane")
        return
    if main_pass_cancelled:
        logging.info("New-test repetitions: skipped, the main pass was cancelled")
        return

    if not args.known_test_list:
        logging.info("New-test repetitions: skipped, no known-test list was passed (the pipeline "
                     "writes one only when the lane has a comparable previous launch)")
        return
    known = load_known_test_list(args.known_test_list)
    if not known:
        logging.info("New-test repetitions: skipped, the known-test list %s is empty",
                     args.known_test_list)
        return
    if len(known) < NEW_TEST_MIN_KNOWN_RATIO * len(results):
        logging.info("New-test repetitions: skipped, the previous launch reported %d tests "
                     "against %d run here, too few to tell new tests from unreached ones",
                     len(known), len(results))
        return

    # One entry per test: a Spark task that reported a result and was then resubmitted leaves
    # two results for one descriptor, and the test must not be repeated twice over.
    seen: Set[str] = set()
    new_passed = []
    num_new_failed = 0
    num_new_skipped = 0
    for result in results:
        uid = result.test_descriptor.descriptor_str_without_attempt_index
        if uid in known or uid in seen:
            continue
        seen.add(uid)
        if result.skipped:
            # Exit code 0, but the test skipped itself and CSI has it as skipped: not a pass, and
            # repeating it would hang reps - 1 executions of nothing on a skipped item while the
            # tag told readers its first attempt passed.
            num_new_skipped += 1
        elif not result.failed:
            new_passed.append(result.test_descriptor)
        else:
            num_new_failed += 1
    logging.info("New tests on this lane: %d passed, %d failed (the failed ones are re-run by "
                 "--fail_repetitions), %d skipped", len(new_passed), num_new_failed,
                 num_new_skipped)
    if not new_passed:
        return

    repeated = sorted(new_passed)
    if len(repeated) > NEW_TEST_LIMIT:
        # Seeded so the sample is reproducible from the build log alone.
        repeated = sorted(random.Random(0).sample(repeated, NEW_TEST_LIMIT))
        logging.info("New-test repetitions: %d new tests is over the limit of %d; repeating a "
                     "sample of %d", len(new_passed), NEW_TEST_LIMIT, len(repeated))

    test_descriptors = [
        test_descriptor.with_attempt_index(i)
        for test_descriptor in repeated
        for i in range(2, reps + 1)
    ]
    log_heading("Running {} new tests {} more times each ({} test attempts)".format(
        len(repeated), reps - 1, len(test_descriptors)))
    # The same environment the main pass ran with, so the workers report into the same CSI suites,
    # plus a marker csi_report.create_test reads for this job only: these executions are
    # repetitions of a new test, not first attempts and not fail repetitions. This has to stay the
    # last job of the run: set_env_on_spark_worker never unsets, executor processes are reused, so
    # a job dispatched after this one would inherit the marker and tag its executions.
    new_test_env_vars = dict(env_vars)
    new_test_env_vars['YB_CSI_NEW_TEST'] = '1'
    # Its own job group: the failure monitor cancels only this job, and its cancellation is not
    # the main pass's.
    new_test_results = run_tests_job_with_resubmits(
        test_descriptors, rerun=False, conf=conf, env_vars=new_test_env_vars,
        job_group=NEW_TESTS_ON_DIFF_JOB_GROUP)

    num_failures_by_test: Dict[str, int] = defaultdict(int)
    for result in new_test_results:
        if result.exit_code != 0:
            num_failures_by_test[result.test_descriptor.descriptor_str_without_attempt_index] += 1
    logging.info("New-test repetitions: %d of %d test attempts produced a result, %d failed",
                 len(new_test_results), len(test_descriptors), sum(num_failures_by_test.values()))
    for test_descriptor in repeated:
        num_failures = num_failures_by_test[test_descriptor.descriptor_str_without_attempt_index]
        if num_failures > 0:
            # The first attempt passed, so the failures are out of the reps runs of the test in
            # this build.
            logging.info("New test failed %d of its %d runs in this build: %s",
                         num_failures, reps, test_descriptor.descriptor_str_without_attempt_index)


# The tests the previous launch of this lane reported, as the pipeline wrote them: one uniqueId
# per line, which is the descriptor string without an attempt index (csi_report.create_test sets
# the item's uniqueId to exactly that), so the comparison is on the raw string and no descriptor
# is parsed or reconstructed.
def load_known_test_list(path: str) -> Set[str]:
    known: Set[str] = set()
    with open(path, 'r') as input_file:
        for line in input_file:
            line = line.strip()
            if line:
                known.add(line)
    logging.info("Loaded %d known tests from %s", len(known), path)
    return known


def skip_disabled_tests(test_descriptors: List[yb_dist_tests.TestDescriptor],
                        disable_list_path: str) -> List[yb_dist_tests.TestDescriptor]:

    from yugabyte.test_descriptor import SimpleTestDescriptor

    logging.info("Loading simple test list from %s", disable_list_path)
    disabled_tests = []
    with open(disable_list_path, 'r') as input_file:
        for line in input_file:
            line = line.strip()
            if line:
                try:
                    disabled_tests.append(SimpleTestDescriptor.parse(line))
                except Exception:
                    logging.exception("Could not parse disabled test line: '%s'", line)
    logging.info("Loaded %d disabled tests from %s", len(disabled_tests), disable_list_path)

    enabled = []
    for td in test_descriptors:
        simple = SimpleTestDescriptor.parse(td.descriptor_str)
        for disabled in disabled_tests:
            if disabled.matches(simple):
                report_skipped_test(td)
                break
        else:
            enabled.append(td)
    logging.info("Remaining enabled tests: %d", len(enabled))
    return enabled


def main() -> None:
    parser = argparse.ArgumentParser(
        description='Run tests on Spark.')
    parser.add_argument('--verbose', action='store_true',
                        help='Enable debug output')
    parser.add_argument('--java', dest='run_java_tests', action='store_true',
                        help='Run Java tests')
    parser.add_argument('--cpp', dest='run_cpp_tests', action='store_true',
                        help='Run C++ tests')
    parser.add_argument('--all', dest='run_all_tests', action='store_true',
                        help='Run tests in all languages')
    parser.add_argument('--test_list',
                        metavar='TEST_LIST_FILE',
                        help='A file with a list of tests to run. Useful when e.g. re-running '
                             'failed tests using a file produced with --failed_test_list.')
    parser.add_argument('--ignore_list',
                        metavar='TEST_LIST_FILE',
                        help='A file with a list of tests to ignore. '
                             'These tests will not be run or reported. Useful to avoid '
                             're-running passed tests of an incomplete run.')
    parser.add_argument('--disable_list',
                        metavar='TEST_LIST_FILE',
                        help='A file with a list of tests to skip. '
                             'Uses test class/name, and may omit cxx_rel_test_binary. '
                             'These tests will not be run but will report as skipped. '
                             'Useful to avoid running known flakey/broken tests.')
    parser.add_argument('--build-root', dest='build_root', required=True,
                        help='Build root (e.g. ~/code/yugabyte/build/debug-gcc-dynamic-community)')
    parser.add_argument('--max-tests', type=int, dest='max_tests',
                        help='Maximum number of tests to run. Useful when debugging this script '
                             'for faster iteration. This number of tests will be randomly chosen '
                             'from the test suite.')
    parser.add_argument('--sleep_after_tests', action='store_true',
                        help='Sleep for a while after test are done before destroying '
                             'SparkContext. This allows to examine the Spark app UI.')
    parser.add_argument('--reports-dir', dest='report_base_dir',
                        help='A parent directory for storing build reports (such as per-test '
                             'run times and whether the Spark job succeeded.)')
    parser.add_argument('--write_report', action='store_true',
                        help='Actually enable writing build reports. If this is not '
                             'specified, we will only read previous test reports to sort tests '
                             'better.')
    parser.add_argument('--save_report_to_build_dir', action='store_true',
                        help='Save a test report to the build directory directly, in addition '
                             'to any reports saved in the common reports directory. This should '
                             'work even if neither --reports-dir or --write_report are specified.')
    parser.add_argument('--no_gzip_full_report',
                        action='store_true',
                        help='Do not gzip the full report (will gzip it by default).')
    parser.add_argument('--test_filter_re',
                        help='A regular expression to filter tests. Not anchored on either end.')
    parser.add_argument('--test_conf',
                        help='A file with a JSON configuration describing what tests to run, '
                             'produced by dependency_graph.py')
    parser.add_argument('--num_repetitions', type=int, default=1,
                        help='Number of times to run each test.')
    parser.add_argument('--fail_repetitions', type=int, default=0,
                        help='Number of times to re-run each failure.')
    parser.add_argument('--new_test_repetitions', type=int, default=0,
                        help='Total number of times to run a test that is new on this lane: after '
                             'the main pass, every test that this lane has not run before and '
                             'that passed here is run this many times minus one more. 0 or 1 '
                             'disables it. Needs --known_test_list to say which tests the lane '
                             'has run before.')
    parser.add_argument('--known_test_list',
                        help='A file path with the tests the previous launch of this lane '
                             'reported, one uniqueId (descriptor without attempt index) per '
                             'line, written by the pipeline from CSI. The baseline '
                             '--new_test_repetitions calls a test new against; without it '
                             'nothing is repeated.')
    parser.add_argument('--pack_target_sec', type=float, default=0,
                        help='Pack several tests into one Spark task, so that a task holds about '
                             'this many seconds of expected run time and a job of short tests '
                             'asks for fewer executors. Tests without an expected run time and '
                             'tests at least this long keep a task of their own. 0, the default, '
                             'runs one test per task. Needs --spark_master_ui_url, and '
                             '--test_durations_file for the main pass.')
    parser.add_argument('--test_durations_file',
                        help='A file path with the run time of tests in a previous launch of this '
                             'lane, written by the pipeline from CSI. One test per line: its '
                             'uniqueId (descriptor without attempt index) and the start and end '
                             'time CSI recorded, separated by tabs. Used by --pack_target_sec for '
                             'the main pass.')
    parser.add_argument('--spark_master_ui_url',
                        help='URL of the Spark master\'s web UI, e.g. http://host:8080. '
                             '--pack_target_sec asks it for the cores other applications hold '
                             'on the cluster, and packs a job only if they are enough for it.')
    parser.add_argument('--failed_test_list',
                        help='A file path to save the list of failed tests to. The format is '
                             'one test descriptor per line.')
    parser.add_argument('--allow_no_tests', action='store_true',
                        help='Allow running with filters that yield no tests to run. Useful when '
                             'debugging.')
    parser.add_argument('--spark-master-url',
                        default=os.environ.get('YB_SPARK_URL_OVERRIDE'),
                        help='Override Spark master URL to use. Useful for debugging.')
    parser.add_argument('--send_archive_to_workers',
                        action='store_true',
                        default=False,
                        help='Create an archive containing everything required to run tests and '
                             'send it to workers instead of assuming an NFS filesystem.')
    parser.add_argument('--recreate_archive_for_workers',
                        action='store_true',
                        help='When --send_archive_to_workers is specified, use this option to '
                             're-create the archive that we would send to workers even if it '
                             'already exists.')
    parser.add_argument('--archive_storage_prefix',
                        help='A gs:// or s3:// prefix. With --send_archive_to_workers, upload the '
                             'archive there and have the workers download it from object storage '
                             'instead of receiving it through Spark from this host. gs:// only '
                             'for a Spark cluster on GCP, s3:// only for one on AWS. Ignored on '
                             'macOS; if the upload fails, the archive goes through Spark.')
    parser.add_argument('--max-num-test_failures', type=int, dest='max_num_test_failures',
                        default=None,
                        help='Maximum number of test failures before aborting the Spark test job.'
                             'Default is {}.'.format(DEFAULT_MAX_NUM_TEST_FAILURES))

    # Failed tests on the baseline: after the diff's failed tests are known, additionally run those
    # same tests on the diff's baseline build as a second Spark job in the same SparkContext,
    # along with the diff re-runs.
    parser.add_argument('--baseline_build_root',
                        help='Build root of the extracted baseline build. If specified, the '
                             'failed tests also run on it.')
    parser.add_argument('--baseline_build_record',
                        help='gs:// or s3:// URL of the record that the baseline build uploads '
                             'once its worker archive is in object storage. If specified, the '
                             'failed tests also run on that build, if the record is there by the '
                             'time they are known. Instead of --baseline_build_root, and needs '
                             'no baseline tree on this host.')
    parser.add_argument('--baseline_repetitions', type=int, default=10,
                        help='Times to run each failed test on the baseline build.')
    parser.add_argument('--baseline_csi_launch',
                        help='UUID of the commit-scoped CSI launch (created by the pipeline) that '
                             'the failed tests on the baseline report to, instead of this '
                             'run\'s own.')
    parser.add_argument('--baseline_commit_id',
                        help='Commit the baseline build was made from. Used to find tests already '
                             'run on it, which are not run again.')
    parser.add_argument('--baseline_status_file',
                        help='File to write the outcome of the failed tests on the baseline to, '
                             'for the pipeline to report as coverage.')
    parser.add_argument('--baseline_test_list_file',
                        help='File to write the tests selected to run on the baseline to, one '
                             'descriptor per line. Written before they run.')

    args = parser.parse_args()
    global g_spark_master_url_override
    g_spark_master_url_override = args.spark_master_url

    # ---------------------------------------------------------------------------------------------
    # Argument validation.

    if args.run_all_tests:
        args.run_java_tests = True
        args.run_cpp_tests = True

    global verbose
    verbose = args.verbose

    configure_logging()

    # Nothing may log before configure_logging(): a log call on the unconfigured root logger
    # installs the default handler, which drops INFO, and configure_logging() then changes nothing.
    global g_pack_target_sec
    global g_spark_master_ui_url
    global g_expected_test_time_sec
    if args.pack_target_sec < 0:
        fatal_error("--pack_target_sec must not be negative, got: {}".format(args.pack_target_sec))
    g_pack_target_sec = args.pack_target_sec
    g_spark_master_ui_url = args.spark_master_ui_url
    if g_pack_target_sec > 0 and args.test_durations_file:
        try:
            g_expected_test_time_sec = load_test_durations(args.test_durations_file)
        except OSError:
            # The file is an optimization input. Without it the main pass runs one test per task.
            logging.exception("Could not read %s; the main pass will not be packed",
                              args.test_durations_file)

    if not args.run_cpp_tests and not args.run_java_tests:
        fatal_error("At least one of --java or --cpp has to be specified")

    conf = yb_dist_tests.conf_from_args(args)

    report_base_dir = args.report_base_dir
    write_report = args.write_report
    if report_base_dir and not os.path.isdir(report_base_dir):
        fatal_error("Report base directory '{}' does not exist".format(report_base_dir))

    if write_report and not report_base_dir:
        fatal_error("--write_report specified but the reports directory (--reports-dir) is not")

    if write_report and not is_writable(report_base_dir):
        fatal_error(
            "--write_report specified but the reports directory ('{}') is not writable".format(
                report_base_dir))

    if args.num_repetitions < 1:
        fatal_error("--num_repetitions must be at least 1, got: {}".format(args.num_repetitions))

    if args.fail_repetitions > 0 and args.num_repetitions > 1:
        fatal_error("--fail_repetitions is not supported with --num_repetitions > 1")

    failed_test_list_path = args.failed_test_list
    if failed_test_list_path and not is_parent_dir_writable(failed_test_list_path):
        fatal_error("Parent directory of failed test list destination path ('{}') is not "
                    "writable".format(args.failed_test_list))

    test_list_path = args.test_list
    if test_list_path and not os.path.isfile(test_list_path):
        fatal_error("File specified by --test_list does not exist or is not a file: '{}'".format(
            test_list_path))

    ignore_list_path = args.ignore_list
    if ignore_list_path and not os.path.isfile(ignore_list_path):
        fatal_error("File specified by --ignore_list does not exist or is not a file: '{}'".format(
            ignore_list_path))

    disable_list_path = args.disable_list
    if disable_list_path and not os.path.isfile(disable_list_path):
        fatal_error("File specified by --disable_list does not exist or is not a file: '{}'".format(
            disable_list_path))

    if args.baseline_build_root and args.baseline_build_record:
        fatal_error("--baseline_build_root and --baseline_build_record are mutually exclusive.")

    if args.baseline_build_record and not args.send_archive_to_workers:
        fatal_error("--baseline_build_record requires --send_archive_to_workers: the workers get "
                    "the baseline tree from its archive.")

    if baseline_requested(args) and not args.baseline_csi_launch:
        # Without a launch to report to there is nothing to show for the failed tests on the
        # baseline, and each of their tasks would fail on the worker setting $YB_CSI_LID. Refuse
        # here instead.
        fatal_error("--baseline_build_root and --baseline_build_record require "
                    "--baseline_csi_launch: the failed tests on the baseline report to their own "
                    "CSI launch, not to this run's.")

    if ('YB_MVN_LOCAL_REPO' not in os.environ and
            args.run_java_tests and
            args.send_archive_to_workers):
        os.environ['YB_MVN_LOCAL_REPO'] = os.path.join(
                conf.build_root, 'm2_repository')
        logging.info("Automatically setting YB_MVN_LOCAL_REPO to %s",
                     os.environ['YB_MVN_LOCAL_REPO'])

    if not args.send_archive_to_workers and args.recreate_archive_for_workers:
        fatal_error("Specify --send_archive_to_workers to use --recreate_archive_for_workers")

    global g_max_num_test_failures
    if not (args.max_num_test_failures or os.environ.get('YB_MAX_NUM_TEST_FAILURES', None)):
        g_max_num_test_failures = DEFAULT_MAX_NUM_TEST_FAILURES
    elif args.max_num_test_failures:
        g_max_num_test_failures = args.max_num_test_failures
    else:
        g_max_num_test_failures = int(str(os.environ.get('YB_MAX_NUM_TEST_FAILURES')))

    # ---------------------------------------------------------------------------------------------
    # End of argument validation.
    # ---------------------------------------------------------------------------------------------

    if os.getenv('YB_SPARK_COPY_MODE') == 'SSH':
        os.environ['YB_BUILD_HOST'] = os.environ['USER'] + '@' + socket.gethostname()
    else:
        os.environ['YB_BUILD_HOST'] = socket.gethostname()
    thirdparty_path = build_paths.BuildPaths(args.build_root).thirdparty_path
    assert thirdparty_path is not None
    os.environ['YB_THIRDPARTY_DIR'] = thirdparty_path

    # ---------------------------------------------------------------------------------------------
    # Start the timer.
    global_start_time = time.time()

    propagate_env_vars()
    collect_tests_time_sec: Optional[float] = None
    if test_list_path:
        test_descriptors = load_test_list(test_list_path)
    else:
        collect_tests_start_time_sec = time.time()
        test_descriptors = collect_tests(conf, args)
        collect_tests_time_sec = time.time() - collect_tests_start_time_sec

    # Includes ignored tests, assuming they already ran/passed.
    initial_num = len(test_descriptors)
    logging.info("Initial number of tests: %d", initial_num)
    num_repetitions = args.num_repetitions
    # For now, we are just dividing test reports into two suites by language.
    # Total number per suite planned also includes ignored & disabled tests.
    num_planned_by_language: Dict[str, int] = defaultdict(int)
    for td in test_descriptors:
        if td.attempt_index == 1:
            num_planned_by_language[td.language] += 1

    if args.save_report_to_build_dir:
        planned_report_paths = []
        planned_report_paths.append(os.path.join(conf.build_root, 'planned_tests.json'))
        planned = []
        for td in test_descriptors:
            planned.append(td.descriptor_str)
        save_json_to_paths('planned tests', planned, planned_report_paths, should_gzip=False)

    if ignore_list_path:
        ignored_tests = load_test_list(ignore_list_path)
        test_descriptors = [td for td in test_descriptors if td not in ignored_tests]
        logging.info("Ignoring %d tests from ignore list %s", initial_num - len(test_descriptors),
                     ignore_list_path)

    # Conf of the baseline tree, set below when it is on this host (--baseline_build_root) and could
    # be prepared. With --baseline_build_record it stays None until plan_baseline_rerun sets it,
    # once the failed tests are known. None after that means they do not run on the baseline.
    baseline_conf: Optional[yb_dist_tests.TestConfig] = None

    # This needs to be done before Spark context initialization.
    # And before the no-tests-to-run check, so that archive can be pre-built.
    if args.send_archive_to_workers:
        archive_exists = (
            conf.archive_for_workers is not None and
            os.path.exists(conf.archive_for_workers))
        if args.recreate_archive_for_workers or not archive_exists:
            archive_sha_path = os.path.join(conf.yb_src_root, ARCHIVE_SHA_FILE_NAME)
            if os.path.exists(archive_sha_path):
                os.remove(archive_sha_path)

            # Java tests run `mvn --offline` on the workers, so the repo has to be in the archive.
            mvn_local_repo = os.environ.get('YB_MVN_LOCAL_REPO')
            if not mvn_local_repo:
                fatal_error(
                    "YB_MVN_LOCAL_REPO is not set, cannot build the archive for workers. Expected "
                    "it to point at the Maven repo inside %s." % conf.build_root)
                return

            create_archive_and_record_checksum(conf, mvn_local_repo)
        else:
            yb_dist_tests.compute_archive_sha256sum(conf)
        publish_archive_to_storage(conf, args.archive_storage_prefix)

    # Same for the baseline tree, if the failed tests are going to run on it. Best-effort like the
    # rest of the baseline work: anything wrong with that tree (an out-of-tree Maven repo, a partial
    # extract) leaves baseline_conf unset, so the failed tests skip the baseline and the diff's own
    # run is untouched.
    if args.baseline_build_root:
        try:
            baseline_conf = prepare_baseline_conf_and_archive(
                args.baseline_build_root, args.send_archive_to_workers,
                args.archive_storage_prefix)
        except Exception:
            logging.exception("Could not prepare the baseline build at %s for the workers; "
                              "not running the failed tests on it", args.baseline_build_root)
            write_baseline_status(args.baseline_status_file, 'skip-prepare-failed')

    if not test_descriptors and not args.allow_no_tests:
        logging.info("No tests to run")
        return

    # If CSI is enabled, we need suites created before reporting any disabled tests.
    # Diff's test run's own launch.
    csi_launch = csi_report.env_launch()
    if test_descriptors:
        csi_suites: Dict[str, str] = {}
        propagated_env_vars['YB_CSI_REPS'] = str(num_repetitions)
        logging.info("Propagating env var %s (value: %s) to Spark workers",
                     'YB_CSI_REPS', num_repetitions)
        csi_lqid = csi_report.launch_qid(launch=csi_launch)
        propagated_env_vars['YB_CSI_QID'] = csi_lqid
        logging.info("Propagating env var %s (value: %s) to Spark workers",
                     'YB_CSI_QID', csi_lqid)
        for suite_name, num_tests in num_planned_by_language.items():
            if args.test_filter_re:
                method = "RegEx"
            elif args.test_list:
                method = "Requested"
            else:
                method = "All"
            (csi_var_name, csi_var_value) = csi_report.create_suite(
                csi_lqid, suite_name, os.getenv('YB_CSI_SUITE', ''), method, num_tests,
                num_repetitions, time.time(), launch=csi_launch)
            csi_suites[suite_name] = csi_var_value
            propagated_env_vars[csi_var_name] = csi_var_value
            logging.info("Propagating env var %s (value: %s) to Spark workers",
                         csi_var_name, csi_var_value)

    if disable_list_path:
        test_descriptors = skip_disabled_tests(test_descriptors, disable_list_path)

    # Actual number to be run after ignored & disabled.
    spark_test_cnt = len(test_descriptors)
    if args.max_tests and spark_test_cnt > args.max_tests:
        logging.info("Randomly selecting {} tests out of {} possible".format(
                args.max_tests, spark_test_cnt))
        random.shuffle(test_descriptors)
        test_descriptors = test_descriptors[:args.max_tests]
        spark_test_cnt = len(test_descriptors)

    if args.verbose:
        for test_descriptor in test_descriptors:
            logging.info("Will run test: {}".format(test_descriptor))

    total_num_tests = spark_test_cnt * num_repetitions
    logging.info("Running {} tests on Spark, {} times each, for a total of {} tests".format(
        spark_test_cnt, num_repetitions, total_num_tests))

    if num_repetitions > 1:
        test_descriptors = [
            test_descriptor.with_attempt_index(i)
            for test_descriptor in test_descriptors
            for i in range(1, num_repetitions + 1)
        ]

    app_name_details = ['{} tests total'.format(total_num_tests)]
    if num_repetitions > 1:
        app_name_details += ['{} repetitions of {} tests'.format(num_repetitions, spark_test_cnt)]
    init_spark_context(conf, app_name_details)

    if baseline_conf is not None and baseline_conf.archive_storage_url is not None:
        # Only the workers that run a task on the baseline tree download it, when they get one.
        logging.info("Baseline test run: enabled; workers download the baseline archive from %s",
                     baseline_conf.archive_storage_url)
    elif baseline_conf is not None and baseline_conf.archive_for_workers is not None:
        # Send the baseline build's worker archive along with the diff's. Workers rebuild the
        # baseline tree at its own yb_src_root - a distinct path from the diff tree
        # (path-identity) - so both can be there at once. Without archives there is nothing to
        # send: the workers are expected to see both trees at their own paths already.
        logging.info("Baseline test run: enabled; sending baseline archive %s to workers",
                     baseline_conf.archive_for_workers)
        # Remember before sending: the re-run phase can lose the application and re-create the
        # context, and the failed-tests-on-baseline job runs inside that recovery, so this archive
        # has to be distributed again to whatever context replaces this one.
        remember_archive_for_workers(baseline_conf.archive_for_workers)
        spark_context.addFile(baseline_conf.archive_for_workers)  # type: ignore

    # By this point, test_descriptors have been duplicated the necessary number of times, with
    # attempt indexes attached to each test descriptor.
    logging.info("Running {} tasks on Spark".format(total_num_tests))
    assert total_num_tests == len(test_descriptors), \
        "total_num_tests={}, len(test_descriptors)={}".format(
                total_num_tests, len(test_descriptors))

    if test_descriptors:
        results = run_tests_job_with_resubmits(test_descriptors, rerun=False, conf=conf,
                                               env_vars=propagated_env_vars)
    else:
        # Allow running zero tests, for testing the reporting logic.
        results = []
    # Read here, right after the main pass: the new-test repetitions must know whether the MAIN
    # pass stopped at the failure threshold, whatever the re-run jobs do to the set in between.
    main_pass_cancelled = ALL_TESTS_ON_DIFF_JOB_GROUP in g_cancelled_job_groups

    test_phase_end_time = time.time()

    # The jobs after the main pass repeat tests that have just run in this build, so the time each
    # took here is the best estimate there is for packing them (plan_spark_tasks). The longest one
    # when a test has several results.
    main_pass_time_sec: Dict[str, float] = {}
    for main_pass_result in results:
        test_name = main_pass_result.test_descriptor.descriptor_str_without_attempt_index
        main_pass_time_sec[test_name] = max(
            main_pass_result.elapsed_time_sec, main_pass_time_sec.get(test_name, 0))
    g_expected_test_time_sec.update(main_pass_time_sec)

    test_exit_codes = set([result.exit_code for result in results])

    # Success if we got results for all the tests we intended to run.
    global_exit_code = 0 if len(results) == total_num_tests else 1

    logging.info("Tests are done, set of exit codes: %s, tentative global exit code: %s",
                 sorted(test_exit_codes), global_exit_code)
    num_tests_by_language: Dict[str, int] = defaultdict(int)
    failures_by_language: Dict[str, int] = defaultdict(int)
    failed_test_desc_strs = []
    failed_test_descriptors = []
    had_errors_copying_artifacts = False

    result: yb_dist_tests.TestResult
    total_artifact_upload_time_sec: float = 0.0
    total_retry_wait_time_sec: float = 0.0
    total_test_run_time_sec: float = 0.0
    for result in results:
        test_language = result.test_descriptor.language
        if result.failed:
            how_test_failed = ""
            if result.exit_code == 0:
                how_test_failed = " in an earlier attempt of its Spark task"
            elif result.failed_without_output:
                how_test_failed = " without any output"
            logging.info("Test failed%s: %s", how_test_failed, result.test_descriptor)
            failures_by_language[test_language] += 1
            failed_test_desc_strs.append(result.test_descriptor.descriptor_str)
            failed_test_descriptors.append(result.test_descriptor)
        result.log_artifact_upload_errors()
        if result.artifact_copy_result:
            total_artifact_upload_time_sec += result.artifact_copy_result.total_time_sec
            total_retry_wait_time_sec += result.artifact_copy_result.total_wait_time_sec
        if result.spark_error_copy_result:
            total_artifact_upload_time_sec += result.spark_error_copy_result.total_time_sec
            total_retry_wait_time_sec += result.spark_error_copy_result.total_wait_time_sec

        total_test_run_time_sec += result.elapsed_time_sec

        num_tests_by_language[test_language] += 1
    logging.info("Total time spent uploading artifacts: %.2f sec (total retry wait time: %.2f sec)",
                 total_artifact_upload_time_sec, total_retry_wait_time_sec)

    if had_errors_copying_artifacts and global_exit_code == 0:
        logging.info("Will return exit code 1 due to errors copying artifacts to build host")
        global_exit_code = 1

    if failed_test_list_path:
        logging.info("Writing the list of failed tests to '{}'".format(failed_test_list_path))
        with open(failed_test_list_path, 'w') as failed_test_file:
            failed_test_file.write("\n".join(failed_test_desc_strs) + "\n")

    for language, num_tests in sorted(num_tests_by_language.items()):
        logging.info("Total tests we ran in {}: {}".format(language, num_tests))

    for language, num_failures in sorted(failures_by_language.items()):
        logging.info("Failures in {} tests: {}".format(language, num_failures))

    wallclock_time_sec = time.time() - global_start_time
    logging.info(f"Wallclock time (collecting and running tests): {wallclock_time_sec:.2f} sec")
    if collect_tests_time_sec is not None:
        logging.info(f"Wallclock time spent collecting tests: {collect_tests_time_sec:.2f} sec")
        logging.info(f"Wallclock time running tests only: "
                     f"{wallclock_time_sec - collect_tests_time_sec:.2f} sec")
    logging.info(f"Total elapsed time running tests on workers: {total_test_run_time_sec:.2f} sec")

    if report_base_dir and write_report or args.save_report_to_build_dir:
        save_report(
            conf=conf,
            report_base_dir=report_base_dir,
            results=results,
            total_elapsed_time_sec=total_test_run_time_sec,
            gzip_full_report=not args.no_gzip_full_report,
            save_to_build_dir=args.save_report_to_build_dir)

    tot_failures = len(failed_test_descriptors)
    if baseline_requested(args):
        # Record the reason when we decided not to run failed tests on baseline.
        if tot_failures == 0:
            write_baseline_status(args.baseline_status_file, 'no-failed-tests')
        elif args.fail_repetitions <= 0:
            # Not worth running failed tests on the baseline if we don't re-run them on the diff.
            write_baseline_status(args.baseline_status_file, 'skip-no-rerun-phase')
        elif tot_failures > REPEAT_FAILURE_LIMIT:
            write_baseline_status(args.baseline_status_file,
                                  'skip-over-cap-{}'.format(tot_failures))
    if tot_failures > 0 and args.fail_repetitions > 0:
        if tot_failures > REPEAT_FAILURE_LIMIT:
            logging.info("Too many failures ({} > {}), not re-running failures".format(
                tot_failures, REPEAT_FAILURE_LIMIT))
        else:
            logging.info("Re-running failed tests {} times each".format(args.fail_repetitions))
            test_descriptors_rerun = [
                test_descriptor.with_attempt_index(i)
                for test_descriptor in failed_test_descriptors
                for i in range(1, args.fail_repetitions + 1)
            ]
            baseline_conf, baseline_test_descriptors = plan_baseline_rerun(
                failed_test_descriptors, conf, baseline_conf, args)
            rerun_results = run_tests_job_with_resubmits(
                test_descriptors_rerun, rerun=True, conf=conf, env_vars=propagated_env_vars,
                baseline_conf=baseline_conf,
                baseline_test_descriptors=baseline_test_descriptors, args=args)
            logging.info("Re-run results: %s  Expected: %s", len(rerun_results),
                         len(test_descriptors_rerun))
            rerun_failed = 0
            for result in rerun_results:
                if result.exit_code != 0:
                    rerun_failed += 1
            logging.info("Number of failures in re-run: %s", rerun_failed)
            rerun_completed = set(
                result.test_descriptor.descriptor_str for result in rerun_results)
            rerun_missing_cnt = len([
                td for td in test_descriptors_rerun if td.descriptor_str not in rerun_completed])
            if (rerun_missing_cnt > 0 and
                    FAILED_TESTS_ON_DIFF_JOB_GROUP not in g_cancelled_job_groups):
                logging.error(
                    "Re-run is incomplete even after re-submissions: no results for %d of %d "
                    "test attempts. Returning a non-zero exit code so the lost re-runs are "
                    "visible, instead of failed tests silently missing their retries.",
                    rerun_missing_cnt, len(test_descriptors_rerun))
                global_exit_code = 1

    try:
        run_new_test_repetitions(args, conf, results, propagated_env_vars, main_pass_cancelled)
    except Exception:
        # Extra runs of new tests are evidence collected on the side. Losing them is not a reason
        # to change the outcome of a build whose tests have already run.
        logging.exception("New-test repetitions failed; continuing")

    for suite_name in csi_suites.keys():
        csi_report.close_item(csi_suites[suite_name], test_phase_end_time, '', [],
                              launch=csi_launch)

    if args.sleep_after_tests:
        # This can be used as a way to keep the Spark app running during debugging while examining
        # its UI.
        time.sleep(600)

    sys.exit(global_exit_code)


if __name__ == '__main__':
    main()
