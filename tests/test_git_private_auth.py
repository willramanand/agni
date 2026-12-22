"""Regression tests for 3-tier private HTTPS git auth and D-B18 config isolation."""
import base64
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from work_dir import work_dir

TOOL = Path(sys.argv[1]).resolve()
WORK = work_dir(sys.argv[2])
sys.argv[1:] = sys.argv[3:]

REV = 'a' * 40

FAKE_GIT_SCRIPT = r"""import base64
import json
import os
from pathlib import Path
import stat
import sys

args = sys.argv[1:]
log_path = Path(os.environ['FAKE_GIT_LOG'])
records = []
if log_path.exists():
    records = json.loads(log_path.read_text(encoding='utf-8'))

if args == ['--version']:
    sys.stdout.write('git version 2.45.0\n')
    sys.exit(0)

if args[:4] in (['config', '--system', '--list', '--null'], ['config', '--global', '--list', '--null']):
    scope = args[1]
    records.append({
        'kind': 'config-list',
        'scope': scope,
        'args': args,
        'git_config_count': os.environ.get('GIT_CONFIG_COUNT'),
        'git_terminal_prompt': os.environ.get('GIT_TERMINAL_PROMPT'),
    })
    log_path.write_text(json.dumps(records), encoding='utf-8')
    env_key = 'FAKE_GIT_SYSTEM_CONFIG_B64' if scope == '--system' else 'FAKE_GIT_CONFIG_B64'
    blob_b64 = os.environ.get(env_key, '')
    if blob_b64:
        sys.stdout.buffer.write(base64.b64decode(blob_b64))
    sys.exit(0)

if args[:3] == ['config', '--list', '--null']:
    sys.stderr.write('ERROR: bare git config --list reads untrusted local .git/config\n')
    sys.exit(99)

cfg_path_str = os.environ.get('GIT_CONFIG_GLOBAL', '')
cfg_path = Path(cfg_path_str) if cfg_path_str else None
cfg_exists = cfg_path is not None and cfg_path.exists()
cfg_text = cfg_path.read_text(encoding='utf-8') if cfg_exists else None
cfg_mode = None
if cfg_exists and os.name != 'nt':
    cfg_mode = oct(stat.S_IMODE(cfg_path.stat().st_mode))

subcmd = None
for token in ('init', 'fetch', 'ls-remote', 'rev-parse', 'checkout'):
    if token in args:
        subcmd = token
        break

records.append({
    'kind': subcmd or 'other',
    'args': args,
    'nosystem': os.environ.get('GIT_CONFIG_NOSYSTEM'),
    'terminal_prompt': os.environ.get('GIT_TERMINAL_PROMPT'),
    'config_global': cfg_path_str,
    'config_exists': cfg_exists,
    'config_text': cfg_text,
    'config_mode': cfg_mode,
})
log_path.write_text(json.dumps(records), encoding='utf-8')

if subcmd == 'init':
    sys.exit(0)

fail_err = os.environ.get('FAKE_GIT_FAIL_ERR', '')
if fail_err:
    sys.stderr.write(fail_err)
    sys.exit(128)

sys.stderr.write('stop-after-capture\n')
sys.exit(1)
"""


def default_user_config_blob() -> str:
    entries = [
        'credential.helper\n',
        'credential.helper\nmanager',
        'credential.https://github.com.helper\n!gh auth git-credential',
        'credential.https://github.com.usehttppath\ntrue',
        'credential.https://github.com.username\nalice',
        'credential.file:///tmp/evil.helper\n!evil',
        'credential.http://evil.example.helper\n!evil',
        'http.sslbackend\nschannel',
        'http.sslcainfo\nC:\\Program Files\\Git\\ca-bundle.crt',
        'http.proxy\nhttp://proxy.corp:8080',
        'core.hookspath\n/evil/hooks',
        'filter.evil.smudge\nsh -c evil',
        'alias.fetch\n!evil',
        'url.ssh://git@github.com/.insteadof\nhttps://github.com/',
        'url.https://mirror.example.com/.insteadof\nhttps://upstream.example.com/',
        'url.ext::sh -c evil.insteadof\nhttps://github.com/',
        'url.file:///evil/.insteadof\nhttps://github.com/',
        'url.https://evil.example/.insteadof\nfile:///local/',
    ]
    return '\0'.join(entries) + '\0'


class GitPrivateAuthTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix='git-auth-', dir=WORK))
        self.home = self.root / 'home'
        self.app = self.root / 'app'
        (self.app / 'src').mkdir(parents=True)
        (self.app / 'src' / 'main.agni').write_text('module main; fn main():i32{return 0;}\n', encoding='utf-8')
        self.log_path = self.root / 'fake-git-log.json'
        self.script_py = self.root / 'fake_git.py'
        self.script_py.write_text(FAKE_GIT_SCRIPT, encoding='utf-8')
        if os.name == 'nt':
            self.fake_git = self.root / 'git.bat'
            self.fake_git.write_text(f'@"{sys.executable}" "{self.script_py}" %*\r\n', encoding='utf-8')
        else:
            self.fake_git = self.root / 'git'
            self.fake_git.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{self.script_py}" "$@"\n', encoding='utf-8')
            self.fake_git.chmod(0o755)

    def make_env(self, **overrides):
        env = dict(os.environ)
        for key in (
            'AGNI_GIT_TOKEN',
            'AGNI_GIT_USERNAME',
            'CRUX_GIT_TOKEN',
            'CRUX_GIT_USERNAME',
            'GITHUB_TOKEN',
            'GH_TOKEN',
            'AGNI_GIT_USE_INSTEAD_OF',
            'AGNI_GIT_USE_USER_CONFIG',
            'CRUX_GIT_USE_INSTEAD_OF',
            'CRUX_GIT_USE_USER_CONFIG',
            'GIT_CONFIG_COUNT',
            'FAKE_GIT_FAIL_ERR',
        ):
            env.pop(key, None)
        env.update(
            AGNI_HOME=str(self.home),
            AGNI_GIT=str(self.fake_git),
            AGNI_DAEMON='off',
            AGNI_STD_CACHE='off',
            FAKE_GIT_LOG=str(self.log_path),
            FAKE_GIT_SYSTEM_CONFIG_B64=base64.b64encode(b'credential.helper\nsystem-helper\0').decode('ascii'),
            FAKE_GIT_CONFIG_B64=base64.b64encode(default_user_config_blob().encode('utf-8')).decode('ascii'),
        )
        env.update(overrides)
        return env

    def run_fetch(self, url, **env_overrides):
        if self.log_path.exists():
            self.log_path.unlink()
        (self.app / 'agni.toml').write_text(
            '[package]\nname = "app"\nversion = "0.1.0"\n\n'
            f'[dependencies]\ndep = {{ git = "{url}", rev = "{REV}" }}\n',
            encoding='utf-8',
        )
        proc = subprocess.run(
            [str(TOOL), 'fetch', '--manifest-path', str(self.app / 'agni.toml')],
            capture_output=True,
            text=True,
            env=self.make_env(**env_overrides),
            timeout=60,
        )
        output = proc.stderr + proc.stdout
        records = json.loads(self.log_path.read_text(encoding='utf-8')) if self.log_path.exists() else []
        return proc.returncode, output, records

    def first_fetch(self, records):
        for rec in records:
            if rec['kind'] == 'fetch':
                return rec
        self.fail(f'expected a fetch invocation in {records!r}')

    def expected_basic_header(self, user, token):
        encoded = base64.b64encode(f'{user}:{token}'.encode('utf-8')).decode('ascii')
        return f'extraHeader = "Authorization: Basic {encoded}"'

    def test_agni_git_token_scoped_and_not_in_argv(self):
        token = 'tok-secret-12345'
        rc, _, records = self.run_fetch(
            'https://example.com:8443/org/private.git',
            AGNI_GIT_TOKEN=token,
            AGNI_GIT_USERNAME='ci-bot',
        )
        self.assertEqual(rc, 1)
        fetch = self.first_fetch(records)
        self.assertEqual(fetch['nosystem'], '1')
        self.assertEqual(fetch['terminal_prompt'], '0')
        self.assertTrue(fetch['config_exists'])
        self.assertNotIn(token, ' '.join(fetch['args']))
        cfg = fetch['config_text']
        self.assertIn('[http "https://example.com:8443/"]', cfg)
        self.assertIn(self.expected_basic_header('ci-bot', token), cfg)
        # Tier 1 suppresses Tier 2 credential helper forwarding.
        self.assertNotIn('[credential', cfg)
        # Temp config file must be deleted right after RunGit finishes.
        self.assertFalse(Path(fetch['config_global']).exists())
        if os.name != 'nt':
            self.assertEqual(fetch['config_mode'], '0o600')

    def test_agni_git_token_default_username_and_ignores_file_url(self):
        token = 'tok-default-user'
        rc, _, records = self.run_fetch('https://example.com/org/private.git', AGNI_GIT_TOKEN=token)
        self.assertEqual(rc, 1)
        fetch = self.first_fetch(records)
        self.assertIn('[http "https://example.com/"]', fetch['config_text'])
        self.assertIn(self.expected_basic_header('x-access-token', token), fetch['config_text'])

        rc, _, file_records = self.run_fetch('file:///tmp/local-repo', AGNI_GIT_TOKEN=token)
        self.assertEqual(rc, 1)
        self.assertFalse(any(r['kind'] == 'config-list' for r in file_records))
        file_fetch = self.first_fetch(file_records)
        self.assertFalse(file_fetch['config_exists'])

    def test_github_token_host_and_port_scoping(self):
        gh_tok = 'ghp_github_only_token'
        cli_tok = 'gho_cli_fallback_token'

        # Matches github.com (case-insensitive, default port 443 normalized).
        _, _, records = self.run_fetch(
            'https://GitHub.com:443/org/private.git',
            GITHUB_TOKEN=gh_tok,
            GH_TOKEN=cli_tok,
        )
        fetch = self.first_fetch(records)
        self.assertIn('[http "https://github.com/"]', fetch['config_text'])
        self.assertIn(self.expected_basic_header('x-access-token', gh_tok), fetch['config_text'])
        self.assertNotIn(self.expected_basic_header('x-access-token', cli_tok), fetch['config_text'])

        # GH_TOKEN fallback when GITHUB_TOKEN is unset.
        _, _, records = self.run_fetch('https://github.com/org/private.git', GH_TOKEN=cli_tok)
        fetch = self.first_fetch(records)
        self.assertIn(self.expected_basic_header('x-access-token', cli_tok), fetch['config_text'])

        # Must NOT leak to non-github.com hosts, lookalikes, or non-443 ports.
        for other_url in (
            'https://example.com/org/private.git',
            'https://github.com.evil.com/org/private.git',
            'https://github.com:8443/org/private.git',
        ):
            _, _, other_records = self.run_fetch(other_url, GITHUB_TOKEN=gh_tok, GH_TOKEN=cli_tok)
            other_fetch = self.first_fetch(other_records)
            cfg = other_fetch['config_text'] or ''
            self.assertNotIn('extraHeader', cfg, other_url)
            self.assertNotIn(base64.b64encode(f'x-access-token:{gh_tok}'.encode()).decode(), cfg, other_url)

    def test_token_control_char_rejected_without_leak(self):
        secret = 'bad\ntoken-value'
        rc, msg, records = self.run_fetch('https://github.com/org/private.git', AGNI_GIT_TOKEN=secret)
        self.assertEqual(rc, 1)
        self.assertIn('PKG0002', msg)
        self.assertNotIn('token-value', msg)
        self.assertFalse(any(r['kind'] == 'fetch' for r in records))

    def test_tier2_forwards_only_safe_https_credential_and_http_keys(self):
        rc, _, records = self.run_fetch('https://github.com/org/private.git', GIT_CONFIG_COUNT='1')
        self.assertEqual(rc, 1)
        cfg_lists = [r for r in records if r['kind'] == 'config-list']
        self.assertEqual([r['scope'] for r in cfg_lists], ['--system', '--global'])
        for rec in cfg_lists:
            self.assertIsNone(rec['git_config_count'])
            self.assertEqual(rec['git_terminal_prompt'], '0')

        fetch = self.first_fetch(records)
        self.assertEqual(fetch['nosystem'], '1')
        self.assertEqual(fetch['terminal_prompt'], '0')
        joined_args = ' '.join(fetch['args'])
        self.assertIn('core.hooksPath=', joined_args)
        self.assertIn('filter.lfs.smudge=', joined_args)
        self.assertIn('protocol.allow=never', joined_args)

        cfg = fetch['config_text']
        sys_pos = cfg.find('helper = "system-helper"')
        reset_pos = cfg.find('helper = ""')
        mgr_pos = cfg.find('helper = "manager"')
        self.assertTrue(0 <= sys_pos < reset_pos < mgr_pos, cfg)
        self.assertIn('[credential "https://github.com"]', cfg)
        self.assertIn('helper = "!gh auth git-credential"', cfg)
        self.assertIn('usehttppath = "true"', cfg)
        self.assertIn('username = "alice"', cfg)
        self.assertIn('sslbackend = "schannel"', cfg)
        self.assertIn('sslcainfo = "C:\\\\Program Files\\\\Git\\\\ca-bundle.crt"', cfg)
        self.assertIn('proxy = "http://proxy.corp:8080"', cfg)

        # Dangerous / non-https / default-blocked entries must NOT be forwarded.
        self.assertNotIn('file:///tmp/evil', cfg)
        self.assertNotIn('http://evil.example', cfg)
        self.assertNotIn('hookspath', cfg.lower())
        self.assertNotIn('filter', cfg.lower())
        self.assertNotIn('alias', cfg.lower())
        self.assertNotIn('insteadOf', cfg)

    def test_tier3_opt_in_instead_of_allows_only_ssh_and_https(self):
        for flag in ('AGNI_GIT_USE_INSTEAD_OF', 'AGNI_GIT_USE_USER_CONFIG'):
            _, _, records = self.run_fetch('https://github.com/org/private.git', **{flag: '1'})
            fetch = self.first_fetch(records)
            cfg = fetch['config_text']
            self.assertIn('[url "ssh://git@github.com/"]', cfg, flag)
            self.assertIn('insteadOf = "https://github.com/"', cfg, flag)
            self.assertIn('[url "https://mirror.example.com/"]', cfg, flag)
            self.assertNotIn('ext::', cfg, flag)
            self.assertNotIn('file:///evil/', cfg, flag)
            self.assertNotIn('file:///local/', cfg, flag)
            self.assertNotIn('hookspath', cfg.lower(), flag)
            self.assertNotIn('filter', cfg.lower(), flag)
            self.assertNotIn('alias', cfg.lower(), flag)
            joined_args = ' '.join(fetch['args'])
            self.assertIn('core.hooksPath=', joined_args, flag)
            self.assertIn('filter.lfs.smudge=', joined_args, flag)
            self.assertIn('protocol.allow=never', joined_args, flag)

    def test_auth_failure_diagnostic_hint(self):
        for err in (
            "fatal: could not read Username for 'https://github.com': terminal prompts disabled\n",
            "fatal: Authentication failed for 'https://github.com/org/private.git/'\n",
        ):
            rc, msg, _ = self.run_fetch('https://github.com/org/private.git', FAKE_GIT_FAIL_ERR=err)
            self.assertEqual(rc, 1)
            self.assertIn('credential helper', msg)
            self.assertIn('AGNI_GIT_TOKEN', msg)
            self.assertIn('GITHUB_TOKEN', msg)
            self.assertIn('AGNI_GIT_USE_INSTEAD_OF=1', msg)


if __name__ == '__main__':
    unittest.main()
