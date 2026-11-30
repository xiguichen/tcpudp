#!/usr/bin/env python3
"""Tests for trigger_render.py's cross-platform behavior.

The Windows branches cannot execute on macOS/Linux, so the platform switch is a
module-level constant these tests flip, and the OS boundary (ctypes, os.kill,
Popen flags) is exercised through small injectable seams. Everything else is a
pure function, so the assertions cover the real logic without a Windows host.

Run from inside render/:

    python3 -m unittest test_trigger_render -v
"""

import ctypes
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import trigger_render  # noqa: E402


class PlatformPatchMixin:
    """Flip the module's platform switch for one test."""

    def patch_platform(self, *, windows=False, macos=False):
        for name, value in (("IS_WINDOWS", windows), ("IS_MACOS", macos)):
            patcher = mock.patch.object(trigger_render, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)


class _FakeFunc:
    """A ctypes function pointer stand-in that accepts argtypes/restype."""

    def __init__(self, impl):
        self.impl = impl
        self.argtypes = None
        self.restype = None

    def __call__(self, *args):
        return self.impl(*args)


class _FakeKernel32:
    """Just enough of kernel32 for _windows_pid_alive."""

    def __init__(self, handle, exit_code=259, last_error=0):
        self.handle = handle
        self.exit_code = exit_code
        self.last_error = last_error
        self.closed = []
        self.OpenProcess = _FakeFunc(self._open_process)
        self.GetExitCodeProcess = _FakeFunc(self._get_exit_code)
        self.CloseHandle = _FakeFunc(self._close)
        self.GetLastError = _FakeFunc(lambda: self.last_error)

    def _open_process(self, access, inherit, pid):
        return self.handle

    def _get_exit_code(self, handle, code_ref):
        code_ref._obj.value = self.exit_code
        return 1

    def _close(self, handle):
        self.closed.append(handle)
        return 1


class PidAliveTest(unittest.TestCase, PlatformPatchMixin):

    def test_windows_path_never_calls_os_kill(self):
        # os.kill(pid, 0) is TerminateProcess(handle, 0) on Windows, so using it
        # as an existence probe would kill the tunnel the keepalive watches.
        self.patch_platform(windows=True)
        with mock.patch.object(
            trigger_render, "_windows_pid_alive", return_value=True
        ) as probe, mock.patch.object(trigger_render.os, "kill") as kill:
            self.assertTrue(trigger_render.pid_alive(4321))
        probe.assert_called_once_with(4321)
        kill.assert_not_called()

    def test_posix_path_still_uses_zero_signal(self):
        self.patch_platform(windows=False)
        with mock.patch.object(trigger_render.os, "kill") as kill:
            self.assertTrue(trigger_render.pid_alive(4321))
        kill.assert_called_once_with(4321, 0)

    def test_windows_probe_reports_still_active(self):
        kernel32 = _FakeKernel32(handle=123, exit_code=259)
        self.assertTrue(trigger_render._windows_pid_alive(42, kernel32=kernel32))
        self.assertEqual([123], kernel32.closed)

    def test_windows_probe_reports_exited_process_dead(self):
        kernel32 = _FakeKernel32(handle=123, exit_code=0)
        self.assertFalse(trigger_render._windows_pid_alive(42, kernel32=kernel32))
        self.assertEqual([123], kernel32.closed)

    def test_windows_probe_treats_access_denied_as_alive(self):
        kernel32 = _FakeKernel32(handle=0, last_error=5)  # ERROR_ACCESS_DENIED
        self.assertTrue(trigger_render._windows_pid_alive(42, kernel32=kernel32))

    def test_windows_probe_treats_missing_process_as_dead(self):
        kernel32 = _FakeKernel32(handle=0, last_error=87)  # ERROR_INVALID_PARAMETER
        self.assertFalse(trigger_render._windows_pid_alive(42, kernel32=kernel32))


class WindowsKernel32PrototypeTest(unittest.TestCase):

    def test_configure_pins_pointer_sized_handles(self):
        kernel32 = _FakeKernel32(handle=123)
        trigger_render._configure_kernel32(kernel32)
        self.assertEqual(ctypes.c_void_p, kernel32.OpenProcess.restype)
        self.assertEqual(ctypes.c_void_p, kernel32.GetExitCodeProcess.argtypes[0])
        self.assertEqual(ctypes.c_void_p, kernel32.CloseHandle.argtypes[0])

    def test_probe_configures_the_real_kernel32_loader(self):
        kernel32 = _FakeKernel32(handle=123)
        fake_windll = mock.Mock(kernel32=kernel32)
        with mock.patch.object(
            trigger_render.ctypes, "windll", fake_windll, create=True
        ):
            self.assertTrue(trigger_render._windows_pid_alive(42))
        self.assertEqual(ctypes.c_void_p, kernel32.OpenProcess.restype)


class SpawnKwargsTest(unittest.TestCase, PlatformPatchMixin):

    def test_posix_detaches_the_session(self):
        self.patch_platform(windows=False)
        self.assertEqual({"start_new_session": True}, trigger_render.spawn_kwargs())

    def test_windows_uses_detached_process_flags(self):
        self.patch_platform(windows=True)
        kwargs = trigger_render.spawn_kwargs()
        self.assertNotIn("start_new_session", kwargs)
        flags = kwargs["creationflags"]
        self.assertTrue(flags & trigger_render.DETACHED_PROCESS)
        self.assertTrue(flags & trigger_render.CREATE_NEW_PROCESS_GROUP)


class PingCommandTest(unittest.TestCase, PlatformPatchMixin):

    def test_windows_uses_n_and_w(self):
        self.patch_platform(windows=True)
        self.assertEqual(
            ["ping", "-n", "5", "-w", "2000", "1.2.3.4"],
            trigger_render.ping_command("1.2.3.4", 5, 2),
        )

    def test_macos_uses_c_and_w_in_milliseconds(self):
        self.patch_platform(macos=True)
        self.assertEqual(
            ["ping", "-c", "5", "-W", "2000", "1.2.3.4"],
            trigger_render.ping_command("1.2.3.4", 5, 2),
        )

    def test_linux_uses_c_and_w_in_seconds(self):
        self.patch_platform()
        self.assertEqual(
            ["ping", "-c", "5", "-W", "2", "1.2.3.4"],
            trigger_render.ping_command("1.2.3.4", 5, 2),
        )


class ParsePingTest(unittest.TestCase, PlatformPatchMixin):

    def test_windows_english_replies_are_averaged(self):
        self.patch_platform(windows=True)
        output = (
            "Reply from 1.2.3.4: bytes=32 time=3ms TTL=56\n"
            "Reply from 1.2.3.4: bytes=32 time=5ms TTL=56\n"
        )
        self.assertAlmostEqual(4.0, trigger_render.parse_ping_ms(output))

    def test_windows_chinese_replies_are_averaged(self):
        self.patch_platform(windows=True)
        output = "来自 1.2.3.4 的回复: 字节=32 时间=3ms TTL=56\n"
        self.assertAlmostEqual(3.0, trigger_render.parse_ping_ms(output))

    def test_windows_sub_millisecond_reply_is_parsed(self):
        self.patch_platform(windows=True)
        output = "Reply from 1.2.3.4: bytes=32 time<1ms TTL=56\n"
        self.assertAlmostEqual(1.0, trigger_render.parse_ping_ms(output))

    def test_macos_summary_is_parsed(self):
        self.patch_platform(macos=True)
        output = "round-trip min/avg/max/stddev = 1.234/5.678/9.012/0.123 ms\n"
        self.assertAlmostEqual(5.678, trigger_render.parse_ping_ms(output))

    def test_linux_summary_is_parsed(self):
        self.patch_platform()
        output = "rtt min/avg/max/mdev = 1.234/5.678/9.012/0.123 ms\n"
        self.assertAlmostEqual(5.678, trigger_render.parse_ping_ms(output))

    def test_unparseable_output_returns_none(self):
        self.patch_platform()
        self.assertIsNone(trigger_render.parse_ping_ms("Request timed out.\n"))


class PingAvgTest(unittest.TestCase, PlatformPatchMixin):

    def test_uses_the_platform_command_and_does_not_force_utf8(self):
        self.patch_platform(windows=True)
        tunnel = trigger_render.RenderTunnel()
        completed = subprocess.CompletedProcess(
            [], 0, "Reply from 1.2.3.4: bytes=32 time=7ms TTL=56\n", ""
        )
        with mock.patch.object(trigger_render, "run", return_value=completed) as runner:
            self.assertAlmostEqual(7.0, tunnel.ping_avg("1.2.3.4"))
        command = runner.call_args.args[0]
        self.assertEqual("ping", command[0])
        self.assertIn("-n", command)
        self.assertIsNone(runner.call_args.kwargs.get("encoding"))


class HostsFileTest(unittest.TestCase, PlatformPatchMixin):

    def test_windows_default_is_the_system_hosts_file(self):
        self.patch_platform(windows=True)
        with mock.patch.dict(os.environ, {"SystemRoot": r"C:\Windows"}, clear=False):
            self.assertEqual(
                os.path.join(r"C:\Windows", "System32", "drivers", "etc", "hosts"),
                trigger_render.default_hosts_file(),
            )

    def test_posix_default_is_etc_hosts(self):
        self.patch_platform()
        self.assertEqual("/etc/hosts", trigger_render.default_hosts_file())

    def test_windows_refuses_to_write_without_admin(self):
        self.patch_platform(windows=True)
        with tempfile.TemporaryDirectory() as tmp:
            hosts = Path(tmp, "hosts")
            hosts.write_text("127.0.0.1 localhost\n", encoding="utf-8")
            tunnel = trigger_render.RenderTunnel()
            tunnel.hosts_file = str(hosts)
            with mock.patch.object(trigger_render, "is_admin", return_value=False):
                self.assertFalse(tunnel._install_hosts("1.2.3.4 x\n", append=True))
            self.assertEqual(
                "127.0.0.1 localhost\n", hosts.read_text(encoding="utf-8")
            )

    def test_windows_writes_when_admin(self):
        self.patch_platform(windows=True)
        with tempfile.TemporaryDirectory() as tmp:
            hosts = Path(tmp, "hosts")
            hosts.write_text("", encoding="utf-8")
            tunnel = trigger_render.RenderTunnel()
            tunnel.hosts_file = str(hosts)
            with mock.patch.object(trigger_render, "is_admin", return_value=True):
                self.assertTrue(tunnel._install_hosts("1.2.3.4 x\n", append=True))
            self.assertIn("1.2.3.4 x", hosts.read_text(encoding="utf-8"))


class PinTunnelHostnameTest(unittest.TestCase):

    def test_reports_the_intended_line_even_when_the_write_fails(self):
        tunnel = trigger_render.RenderTunnel()
        tunnel.hosts_file = "/nonexistent/hosts"
        with mock.patch.object(
            tunnel, "probe_best_edge_ip", return_value="162.159.38.209"
        ), mock.patch.object(tunnel, "_hosts_lines", return_value=[]), mock.patch.object(
            tunnel, "_install_hosts", return_value=False
        ):
            message, ok = tunnel.pin_tunnel_hostname("x.trycloudflare.com")
        self.assertFalse(ok)
        self.assertEqual("pinned 162.159.38.209", message)


class StrayTunnelCommandTest(unittest.TestCase, PlatformPatchMixin):

    def test_windows_uses_powershell_and_matches_our_port(self):
        self.patch_platform(windows=True)
        command = trigger_render.stray_tunnel_command(8080)
        self.assertEqual("powershell", command[0])
        joined = " ".join(command)
        self.assertIn("cloudflared.exe", joined)
        self.assertIn(":8080", joined)
        self.assertNotIn("pkill", joined)

    def test_posix_uses_pkill(self):
        self.patch_platform()
        command = trigger_render.stray_tunnel_command(8080)
        self.assertEqual("pkill", command[0])
        self.assertIn(":8080", " ".join(command))


class CheckoutInfoFileTest(unittest.TestCase):

    def test_checks_out_both_the_shell_and_batch_commands(self):
        tunnel = trigger_render.RenderTunnel()
        with mock.patch.object(tunnel, "git") as git:
            tunnel.checkout_info_file()
        git.assert_called_once_with(
            "checkout",
            tunnel.branch,
            "--",
            f"{tunnel.info_dir}/cloudflare.sh",
            f"{tunnel.info_dir}/cloudflare.bat",
        )


class LanIpTest(unittest.TestCase):

    def test_override_wins(self):
        tunnel = trigger_render.RenderTunnel()
        with mock.patch.dict(os.environ, {"TCPUDP_LAN_IP": "10.0.0.5"}):
            self.assertEqual("10.0.0.5", tunnel.lan_ip())

    def test_falls_back_to_loopback_without_a_route(self):
        tunnel = trigger_render.RenderTunnel()
        env = dict(os.environ)
        env.pop("TCPUDP_LAN_IP", None)
        with mock.patch.dict(os.environ, env, clear=True), mock.patch.object(
            trigger_render.socket, "socket", side_effect=OSError
        ):
            self.assertEqual("127.0.0.1", tunnel.lan_ip())


class WriteLocalTunnelInfoTest(unittest.TestCase):

    def test_sh_is_lf_and_bat_is_crlf(self):
        with tempfile.TemporaryDirectory() as tmp:
            tunnel = trigger_render.RenderTunnel()
            tunnel.info_dir = tmp
            self.assertTrue(tunnel.write_local_tunnel_info("abc.trycloudflare.com"))
            sh = Path(tmp, "cloudflare.sh").read_bytes()
            bat = Path(tmp, "cloudflare.bat").read_bytes()
        self.assertNotIn(b"\r\n", sh)
        self.assertIn(b"\r\n", bat)
        self.assertIn(b"abc.trycloudflare.com", sh)


if __name__ == "__main__":
    unittest.main()
