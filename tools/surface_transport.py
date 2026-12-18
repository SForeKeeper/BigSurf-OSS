"""How the tools run a command on the Surface (Repo R6, #832). Imported by path; python3 -I.

Every tool that drives the Surface goes through transport(): tools/surface.py (ssh_run, boot_probe, root_sh),
tools/stage-xe.py (SshTransport, and through it stage-auxkc.py, stage-display.py and stage-metal-plugin.py),
tools/provision.py (Host), tools/surface-gui.py, tools/route-report.py, tools/route-ledger.py and
tools/wifi-en0-rename.py.

Two kinds, chosen by private/surface-access.json:

  ssh     `ssh -o BatchMode=yes -o ConnectTimeout=N user@host COMMAND` (the default). On the development Mac host is
          an alias of the Surface; on the Surface itself (bigsurf.py bootstrap) it is localhost, the loopback path.
  local   COMMAND runs on this machine the way sshd runs it: `<login shell> -c COMMAND` in the home directory, with
          sshd's environment (HOME, USER, LOGNAME, SHELL, PATH=/usr/bin:/bin:/usr/sbin:/sbin, LANG and LC_* kept),
          stdin, stdout, stderr and exit status as ssh passes them. Only an access file that says "on_device": true
          (the clone runs on the Surface) may select it, so a development Mac never runs Surface commands on itself.

The access file's "transport" ("ssh" or "local") selects the kind; the environment variable BIGSURF_TRANSPORT
overrides it for one command (the loopback/local parity check). A tool given an explicit --host other than the
access file's keeps ssh to that host.
"""
import json
import os
import pathlib
import pwd
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[1]
ACCESS = ROOT / 'private/surface-access.json'
KINDS = ('ssh', 'local')
SSHD_PATH = '/usr/bin:/bin:/usr/sbin:/sbin'   # macOS sshd's PATH for a non-interactive command


class TransportError(Exception):
    pass


def read_access(path=ACCESS):
    path = pathlib.Path(path)
    return json.loads(path.read_text()) if path.is_file() else None


def target_of(access):
    return f"{access['user']}@{access['host']}"


class Ssh:
    kind = 'ssh'

    def __init__(self, target, connect_timeout=10):
        if not target or str(target).startswith('-'):
            raise TransportError(f'bad ssh host {target!r}')
        self.target, self.connect_timeout = str(target), connect_timeout

    def argv(self, command, connect_timeout=None):
        return ['ssh', '-o', 'BatchMode=yes', '-o', f'ConnectTimeout={connect_timeout or self.connect_timeout}',
                self.target, command]

    def run(self, command, data=None, timeout=300, capture=True, text=False, connect_timeout=None):
        """subprocess.run of COMMAND on the Surface; raises subprocess.TimeoutExpired as subprocess.run does."""
        return subprocess.run(self.argv(command, connect_timeout), input=data, capture_output=capture, text=text,
                              timeout=timeout)

    def describe(self):
        return f'ssh {self.target}'


class Local:
    kind = 'local'

    def __init__(self, shell=None, home=None, path=SSHD_PATH, user=None):
        entry = pwd.getpwuid(os.getuid())
        self.user = user or entry.pw_name
        self.shell = shell or entry.pw_shell or '/bin/sh'
        self.home = str(home or entry.pw_dir)
        self.path = path

    def environment(self):
        env = {'HOME': self.home, 'USER': self.user, 'LOGNAME': self.user, 'SHELL': self.shell, 'PATH': self.path}
        env.update({k: v for k, v in os.environ.items() if k == 'LANG' or k.startswith('LC_')})
        return env

    def run(self, command, data=None, timeout=300, capture=True, text=False, connect_timeout=None):
        return subprocess.run([self.shell, '-c', command], input=data, capture_output=capture, text=text,
                              timeout=timeout, cwd=self.home, env=self.environment())

    def describe(self):
        return f'local ({self.shell} -c, as {self.user})'


def kind_of(access):
    """The transport kind the access file (and BIGSURF_TRANSPORT) selects; refuses local off the device."""
    kind = os.environ.get('BIGSURF_TRANSPORT') or (access or {}).get('transport') or 'ssh'
    if kind not in KINDS:
        raise TransportError(f'transport {kind!r} is not one of {", ".join(KINDS)}')
    if kind == 'local' and (access or {}).get('on_device') is not True:
        raise TransportError('the local transport runs commands on this machine: only a clone on the Surface '
                             '(access file "on_device": true, tools/bigsurf.py bootstrap) may select it')
    return kind


def transport(access, host=None, connect_timeout=10):
    """The transport to the Surface the access file names. HOST (a tool's --host) other than the access file's own
    host or user@host is ssh to that host."""
    if host and (not access or host not in (access.get('host'), target_of(access))):
        return Ssh(host, connect_timeout)
    if not access:
        raise TransportError(f'no {ACCESS.relative_to(ROOT)} (host, user, sudo_password)')
    if kind_of(access) == 'local':
        return Local()
    return Ssh(host or target_of(access), connect_timeout)
