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
from unittest.mock import MagicMock, patch

from ybops.cloud.common.cloud import AbstractCloud
from ybops.common.exceptions import YBOpsRuntimeError

KEY = "/certs/node.key"


def _out(exited=0, stdout=""):
    return SimpleNamespace(exited=exited, stdout=stdout, stderr="")


class TestVerifyCertsKeyAccess(TestCase):
    """A key readable only by the yugabyte user must pass when the ssh user is not yugabyte."""

    def _verify(self, key_readable_by_ssh_user, key_readable_by_yugabyte):
        commands = []

        def run(cmd, **kwargs):
            commands.append(cmd)
            if cmd.startswith("sudo -n -u yugabyte "):
                return _out(0 if key_readable_by_yugabyte else 1)
            if cmd == "test -r {}".format(KEY):
                return _out(0 if key_readable_by_ssh_user else 1)
            if cmd.startswith("test -r "):
                return _out(0)
            # Stop after the readability checks, which is all that is under test.
            raise StopIteration

        shell = MagicMock()
        shell.run_command_raw.side_effect = run
        # which openssl
        shell.check_exec_command.side_effect = YBOpsRuntimeError("no openssl")
        with patch("ybops.cloud.common.cloud.RemoteShell", return_value=shell):
            AbstractCloud.verify_certs(
                MagicMock(), "/certs/ca.crt", "/certs/node.crt", KEY, {})
        return commands

    def test_key_readable_by_ssh_user_does_not_use_sudo(self):
        commands = self._verify(True, False)
        self.assertFalse(any("sudo" in c for c in commands))

    def test_key_readable_only_by_yugabyte_passes(self):
        commands = self._verify(False, True)
        self.assertIn("sudo -n -u yugabyte test -r {}".format(KEY), commands)

    def test_key_unreadable_by_everyone_fails(self):
        with self.assertRaises(YBOpsRuntimeError) as ctx:
            self._verify(False, False)
        self.assertIn("is absent or is not readable", str(ctx.exception))
