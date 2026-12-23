"""Isolated GTK frontend with deterministic CLI fixtures. No live accounts."""
import base64
import concurrent.futures
import http.server
import threading
import sqlite3
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request


class LocalModel(http.server.BaseHTTPRequestHandler):
    """Use the actual Icarus agent and MCP client with deterministic SSE."""
    requests = []
    intermediate_usage = None
    goal_step = None
    live_goal = None

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.requests.append(body)
        self.send_response(200)
        if body.get('stream') is False:
            self.send_header('Content-Type', 'application/json')
            self.end_headers()
            msg = dict(role='assistant', content='Workspace checked successfully. Continue with the next task.')
            self.wfile.write(json.dumps(dict(choices=[dict(message=msg, finish_reason='stop')])).encode())
            return
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        if LocalModel.goal_step is not None:
            step = LocalModel.goal_step
            if step == 2:
                # Hold the model turn open until GTK has shown the tool result.
                for _ in range(50):
                    state = call('chat.state')
                    if 'Live objective' in state['goal_summary']:
                        LocalModel.live_goal = state
                        break
                    time.sleep(.05)
            name, args = [('create_goal', dict(objective='Live objective')),
                          ('update_goal', dict(status='progress', evidence='Checked in chat')),
                          ('update_goal', dict(status='complete', evidence='Verified'))][step]
            LocalModel.goal_step = step + 1 if step < 2 else None
            fn = dict(name=name, arguments=json.dumps(args))
            tool = dict(id=f'live_{step}', index=0, type='function', function=fn)
            parts = [(dict(role='assistant', tool_calls=[tool]), 'tool_calls')]
        elif len(self.requests) == 1:
            fn = dict(name='mcp__monkeybyte__workspace_info', arguments='{}')
            tool = dict(id='call_workspace', index=0, type='function', function=fn)
            calls = [tool]
            if '--commands' not in sys.argv:
                for action in ('store', 'get'):
                    args = dict(action=action, name='fixture')
                    if action == 'store':
                        args.update(kind='note', fields={'text': 'fixture-private-note'})
                    fn = dict(name='mcp__monkeybyte__vault', arguments=json.dumps(args))
                    calls.append(dict(id='call_' + action, index=len(calls), type='function', function=fn))
            parts = [(dict(role='assistant', tool_calls=calls), 'tool_calls')]
        else:
            # The tool round should be visible before the final reply.
            for _ in range(30):
                LocalModel.intermediate_usage = call('app.usage')['text']
                if LocalModel.intermediate_usage:
                    break
                time.sleep(.05)
            parts = [(dict(role='assistant', content='WORKS'), None), ({}, 'stop')]
        for delta, reason in parts:
            choice = dict(index=0, delta=delta, finish_reason=reason)
            chunk = json.dumps(dict(id='reply', model='generic-local', choices=[choice]))
            self.wfile.write(f'data: {chunk}\n\n'.encode())
        usage = dict(prompt_tokens=47000, completion_tokens=1000, total_tokens=48000,
                     prompt_tokens_details=dict(cached_tokens=42000))
        if len(self.requests) == 1:
            usage = dict(prompt_tokens=30000, completion_tokens=2000, total_tokens=32000, cached_tokens=0)
        elif len(self.requests) == 3:
            usage = dict(prompt_tokens=63000, completion_tokens=1000, total_tokens=64000)
        frame = json.dumps(dict(id='reply', model='generic-local', choices=[], usage=usage))
        self.wfile.write(f'data: {frame}\n\n'.encode())
        self.wfile.write(b'data: [DONE]\n\n')


def call(command, **args):
    body = json.dumps(dict(command=command, args=args)).encode()
    with urllib.request.urlopen(f'http://127.0.0.1:{port}/api/ui/control', body, timeout=25) as response:
        return json.load(response)


def claim_control_port():
    # bind(0) followed by close lets a parallel model server claim our port
    # while GTK starts. Pick outside the kernel's ephemeral range and hold
    # a Linux abstract-socket reservation across the handoff to the child.
    low, high = map(int, Path('/proc/sys/net/ipv4/ip_local_port_range').read_text().split())
    for offset in range(65536 - 1024):
        candidate = 1024 + (os.getpid() + offset) % (65536 - 1024)
        if low <= candidate <= high:
            continue
        reservation = socket.socket(socket.AF_UNIX)
        try:
            reservation.bind(f'\0monkeybyte-test-{candidate}')
            with socket.socket() as probe:
                probe.bind(('127.0.0.1', candidate))
            return reservation, candidate
        except OSError:
            reservation.close()
    raise RuntimeError('No free loopback control port')


def ready(engine):
    for _ in range(120):
        assert child.poll() is None
        try:
            state = call('chat.state')
            if state.get('engine') == engine and not state['history_loading'] and not state['discovering']:
                return state
        except OSError:
            pass
        time.sleep(.1)
    raise AssertionError(f'{engine} not ready')


def saved_codex_thread():
    with sqlite3.connect(root / 'data/monkeybyte/monkeybyte.db') as db:
        return db.execute('select value from settings where key=?',
                          ('codex.thread.' + str(ws),)).fetchone()


def check_commands():
    def wait_goal(expected):
        for _ in range(60):
            status = call('chat.state')['goal_status']
            if status == expected:
                return
            time.sleep(.05)
        raise AssertionError((engine, expected, status))

    def send(command, *expected):
        result = call('chat.send', text=command, timeout_s=15)
        assert result.get('reason') == 'done', (command, result, call('chat.state')['visible_text'])
        for _ in range(60):
            visible = str(call('chat.state')['visible_text'])
            if any(word in visible for word in expected):
                break
            time.sleep(.05)
        else:
            raise AssertionError((engine, command, visible))
        print(engine, command.strip(), 'OK', flush=True)
        return visible

    for engine in ('icarus', 'codex', 'kimi'):
        if engine != 'icarus':
            assert call('chat.engine', engine=engine)['ok']
        ready(engine)
        if engine == 'icarus':
            send('test workspace', 'WORKS')
            send('test without cache metrics', 'WORKS')
        visible = send('/help', 'Commands for ' + engine)
        assert ('/review' in visible) == (engine != 'kimi')
        send('/status', 'User turns')
        send('/model', 'Current model')
        send('/skills', *(['Available skills', 'No skills available.'] if engine == 'icarus' else ['fixture-skill']))
        if engine == 'codex':
            assert saved_codex_thread() is None, '/skills must not save an empty session'
            # Hold the native compaction open while the user steers. The
            # correction must survive as the next prompt, exactly once.
            with concurrent.futures.ThreadPoolExecutor() as pool:
                pending = pool.submit(send, '/compact  ', 'Context compacted')
                for _ in range(100):
                    if (root / 'compacting').exists():
                        break
                    time.sleep(.05)
                assert (root / 'compacting').exists()
                assert call('chat.steer', text='test correction')['ok']
                (root / 'continue').touch()
                pending.result()
                assert (root / 'corrections').read_text() == 'test correction'
        else:
            send('/compact  ', 'Context compacted')
        if engine == 'kimi':
            assert call('chat.send', text='/review', timeout_s=5)['reason'] == 'error'
        elif engine == 'codex':
            assert send('/review', 'Review completed').count('Review completed') == 1
        else:
            send('/review', 'WORKS')
            assert 'Review the uncommitted changes' in str(LocalModel.requests[-1]['messages'])
            assert 'Workspace checked successfully' in str(LocalModel.requests[-1]['messages'])
        send('/goal create test goal', 'test goal')
        wait_goal('blocked' if engine == 'icarus' else 'complete')
        if engine == 'icarus':
            assert call('chat.send', text='/goal edit', timeout_s=5)['ok']
            for _ in range(50):
                if call('chat.state')['goals_visible'] and not call('chat.state')['processing']:
                    break
                time.sleep(.05)
            assert call('chat.state')['goals_visible'], call('chat.state')['goal_summary']
            send('/goal budget 50000', 'Remaining tokens')
            assert '32000 tokens left' in call('chat.state')['goal_summary']
            send('/goal edit Updated objective', 'Updated objective')
            assert 'Updated objective' in call('chat.state')['goal_summary']
        send('/fork', 'Continuing on fork')
        wait_goal('')
        if engine == 'icarus':
            send('test after fork', 'WORKS')
            assert call('chat.send', text='/goals', timeout_s=5)['ok']
            for _ in range(60):
                state = call('chat.state')
                if state['goals_visible'] and not state['processing']:
                    break
                time.sleep(.05)
            LocalModel.goal_step = 0
            send('Track this task', 'WORKS')
            live = LocalModel.live_goal
            assert live and live['processing'] and live['goals_visible'], live
            assert live['goal_refresh_enabled'] and live['goal_status'] == 'active'
            assert any(m.get('role') == 'tool' and 'Checked in chat' in str(m.get('content'))
                       for m in LocalModel.requests[-2]['messages'])
            wait_goal('complete')
            assert 'Review the uncommitted changes' in str(LocalModel.requests[-1]['messages'])
        else:
            send('/skills', 'fixture-skill')
    # Close the KAP child before terminating the GTK process.
    assert call('chat.engine', engine='icarus')['ok']
    ready('icarus')


with tempfile.TemporaryDirectory(prefix='mb-cli-ui-') as home:
    root = Path(home)
    (root / '.kimi-code').mkdir()
    profile = root / '.kimi-code/mcp.json'
    profile.write_text('{"mcpServers":{}}')
    (root / 'data/monkeybyte').mkdir(parents=True)
    with sqlite3.connect(root / 'data/monkeybyte/monkeybyte.db') as db:
        db.execute("create table settings(key text primary key,value text not null)")
        if '--commands' not in sys.argv:
            db.execute("insert into settings values('agent.auto_approve','1')")
            db.execute("insert into settings values(?, 'missing')", ('codex.thread.' + str(root / 'project'),))
        db.execute("insert into settings values('codex.sandbox','read-only')")
        db.execute("insert into settings values('kimi.permission_mode','yolo')")
    ws = root / 'project'
    ws.mkdir()
    (root / 'outside.txt').write_text('Do not open')
    (ws / 'hello.txt').write_text('Héllo')
    # Wide fixture keeps the plan and full-width preview in the same viewport.
    for name in ('preview.png', 'generated.png'):
        (ws / name).write_bytes(base64.b64decode(
            'iVBORw0KGgoAAAANSUhEUgAAAAQAAAABCAIAAAB2XpiaAAAAC0lEQVR4nGNgQAIAAA0AATBGj/4AAAAASUVORK5CYII='))
    for name in ['codex', 'kimi', 'opencode']:
        path = root / name
        shutil.copyfile(Path(__file__).with_name('cli_fixture.py'), path)
        path.chmod(0o700)
    control_reservation, port = claim_control_port()
    env = dict(HOME=home, XDG_DATA_HOME=home+'/data', XDG_CONFIG_HOME=home+'/config',
               XDG_CACHE_HOME=home+'/cache', GSETTINGS_SCHEMA_DIR=sys.argv[2],
               GSETTINGS_BACKEND='memory', MONKEYBYTE_CONTROL_PORT=str(port),
               GSK_RENDERER='cairo', GTK_A11Y='none', PATH=home+':'+os.environ['PATH'],
               DISPLAY=os.environ['DISPLAY'], LANG='C.UTF-8')
    if '--commands' in sys.argv:
        env['TEST_COMMANDS'] = '1'
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), LocalModel)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    subprocess.run([sys.argv[3], 'app-server'], cwd=home, env=env, check=True,
                   input=b'{"id":1,"method":"initialize"}\n{"id":2,"method":"model/list"}\n')
    with sqlite3.connect(root / 'data/daedalus/daedalus.db') as db:
        db.execute("insert into providers(name,host,api_key,plugin) values('strata',?,'','strata')",
                   (f'http://127.0.0.1:{server.server_port}',))
        db.execute("insert into models values('fixture','strata','generic-local',128000,0)")
    child = subprocess.Popen([sys.argv[1], ws], env=env, cwd=home)
    try:
        if '--commands' in sys.argv:
            check_commands()
            sys.exit(0)
        state = ready('icarus')
        assert state['approval_visible'] and not state['access_visible']
        assert (state['approval_choices'], state['approval_index']) == (2, 1)
        assert call('chat.send', text='test workspace', timeout_s=20)['reason'] == 'done'
        for _ in range(30):
            usage = call('app.usage')['text']
            if 'Cached 42k' in usage:
                break
            time.sleep(.05)
        assert usage == ' · Tokens 48k · Context 38% · Cached 42k', usage
        assert LocalModel.intermediate_usage == ' · Tokens 32k · Context 25% · Cached 0', LocalModel.intermediate_usage
        first, second = LocalModel.requests
        names = {entry['function']['name'] for entry in first['tools']}
        expected = {'app_ui_control', 'show_media', 'brain', 'vault', 'web_fetch', 'web_search', 'editor_open',
                    'browser_open', 'browser_read', 'editor_replace_selection', 'editor_selection', 'workspace_info'}
        assert {'mcp__monkeybyte__' + name for name in expected} <= names, names
        assert not expected.intersection(names), names
        assert any(m.get('role') == 'tool' and str(ws) in str(m) for m in second['messages'])
        assert any(m.get('role') == 'tool' and 'fixture-private-note' in str(m) for m in second['messages'])
        with sqlite3.connect(root / 'data/daedalus/daedalus.db') as db:
            row = db.execute("select * from vault_entries where name='fixture'").fetchone()
            assert row and 'fixture-private-note' not in str(row)
        assert call('chat.send', text='test without cache metrics', timeout_s=20)['reason'] == 'done'
        for _ in range(30):
            usage = call('app.usage')['text']
            if 'Tokens 64k' in usage:
                break
            time.sleep(.05)
        assert usage == ' · Tokens 64k · Context 50%', usage
        assert call('chat.send', text='/compact', timeout_s=15)['reason'] == 'done'
        for _ in range(30):
            visible = str(call('chat.state')['visible_text'])
            if 'Context compacted' in visible: break
            time.sleep(.05)
        assert 'Context compacted' in visible and '/compact' not in visible, visible
        for engine in ('codex', 'kimi'):
            assert call('chat.engine', engine=engine)['ok']
            state = ready(engine)
            assert state['approval_visible'] and state['access_visible'] == (engine == 'codex')
            assert (state['approval_choices'], state['approval_index']) == (
                (3, 1) if engine == 'kimi' else (2, 0))
            assert not state['steer_enabled'] and not state['steer_highlighted']
            regions = state['regions']
            assert regions['microphone']['height'] == regions['input']['height'] > 0
            assert state['thinking_levels'] == ['low'], state
            expected_usage = ('Weekly 80% left' if engine == 'codex' else
                              '5h 99% left · Weekly 40% left · Code/mo 5% left · Monthly 75% left')
            for _ in range(30):
                usage = call('app.usage')['text']
                if expected_usage in usage:
                    break
                time.sleep(.05)
            assert expected_usage in usage and 'Tokens' not in usage, usage
            if engine == 'kimi':
                with concurrent.futures.ThreadPoolExecutor() as pool:
                    pending = pool.submit(call, 'chat.send', text='test', timeout_s=15)
                    for _ in range(60):
                        time.sleep(.05)
                        if call('chat.state')['processing']:
                            break
                    else:
                        raise AssertionError('No active KAP turn')
                    for _ in range(4):
                        state = call('chat.state')
                        assert state['steer_enabled'] and state['steer_highlighted']
                        time.sleep(.06)
                    assert call('chat.steer', text='correct')['ok']
                    result = pending.result()
            else:
                # Identical message with a different error code must fail closed.
                (root / 'read-error').touch()
                assert call('chat.send', text='/skills', timeout_s=15)['reason'] == 'error'
                assert saved_codex_thread() == ('missing',)
                (root / 'read-error').unlink()
                result = call('chat.send', text='test', timeout_s=15)
                assert saved_codex_thread() == ('x',), result
            assert result['reason'] == 'done', result
            for _ in range(30):
                if 'WORKS' in str(call('chat.state')['visible_text']):
                    break
                time.sleep(.1)
            else:
                raise AssertionError("No streamed response")
            state = call('chat.state')
            if engine == 'kimi':
                visible = str(state['visible_text'])
                assert 'fixture_tool' in visible and 'done' in visible and 'running' not in visible, visible
            usage = call('app.usage')['text']
            if engine == 'codex':
                visible = str(state['visible_text'])
                assert 'Generated image' in visible and 'Agent studio' in visible, visible
                assert 'Plan' in visible and '1/1' in visible, visible
                assert usage == ' · Tokens 48k · Cached 42k · Weekly 78% left', usage
            else:
                assert usage == ' · Tokens 720 · Cached 400 · ' + expected_usage, usage
            assert call('chat.send', text='/compact', timeout_s=15)['reason'] == 'done'
            for _ in range(30):
                visible = str(call('chat.state')['visible_text'])
                if 'Context compacted' in visible: break
                time.sleep(.05)
            assert 'Context compacted' in visible and '/compact' not in visible, (engine, visible)
            assert call('chat.send', text='test after compact', timeout_s=15)['reason'] == 'done'
            if engine == 'kimi':
                for _ in range(30):
                    visible = str(call('chat.state')['visible_text'])
                    if 'AFTER COMPACT' in visible: break
                    time.sleep(.05)
                assert 'AFTER COMPACT' in visible, visible
                with concurrent.futures.ThreadPoolExecutor() as pool:
                    pending = pool.submit(call, 'chat.send', text='interrupt test', timeout_s=15)
                    for _ in range(50):
                        if call('chat.state').get('processing'):
                            break
                        time.sleep(.1)
                    for _ in range(10):
                        time.sleep(.08)
                        state = call('chat.state')
                        assert state['steer_enabled'] and state['steer_highlighted']
                    for _ in range(30):
                        usage = call('app.usage')['text']
                        if '5h 75% left' in usage: break
                        time.sleep(.05)
                    assert '5h 75% left' in usage, usage
                    assert call('chat.cancel')['cancelled']
                    assert pending.result()['reason'] == 'cancelled'
                assert call('chat.engine', engine='codex')['ok']
                ready('codex')
                assert call('chat.engine', engine='kimi')['ok']
                assert ready('kimi')['approval_index'] == 1
                for _ in range(30):
                    if 'RESTORED' in str(call('chat.state')['visible_text']):
                        break
                    time.sleep(.1)
                else:
                    raise AssertionError("No Kimi session replay")
                # The restored history has no live AppSession yet. /compact must
                # resume the saved CLI thread instead of requiring a prior prompt.
                assert call('chat.send', text='/compact', timeout_s=15)['reason'] == 'done'
                for _ in range(30):
                    visible = str(call('chat.state')['visible_text'])
                    if 'Context compacted' in visible: break
                    time.sleep(.05)
                assert 'Context compacted' in visible and '/compact' not in visible, visible
            assert profile.read_text() == '{"mcpServers":{}}'
            assert call('chat.clear')['ok']
            for _ in range(30):
                usage = call('app.usage')['text']
                if 'Tokens' not in usage:
                    break
                time.sleep(.05)
            assert 'Weekly' in usage and 'Tokens' not in usage, usage
            assert (ws / 'hello.txt').read_text() == 'Héllo'
        assert call('chat.engine', engine='opencode')['ok']
        ready('opencode')
        with concurrent.futures.ThreadPoolExecutor() as pool:
            pending = pool.submit(call, 'chat.send', text='initial task', timeout_s=15)
            for _ in range(120):
                if (root / 'opencode-active').exists():
                    break
                time.sleep(.05)
            assert (root / 'opencode-active').exists(), call('chat.state')
            assert call('chat.steer', text='change direction')['ok']
            assert pending.result()['reason'] == 'done'
        for _ in range(60):
            if 'STEERING VERIFIED' in str(call('chat.state')['visible_text']):
                break
            time.sleep(.05)
        else:
            raise AssertionError(call('chat.state')['visible_text'])
        assert call('chat.engine', engine='icarus')['ok']
        ready('icarus')
        assert call('chat.engine', engine='opencode')['ok']
        assert 'STEERING VERIFIED' in str(ready('opencode')['visible_text'])
        (root / 'opencode-active').unlink()
        with concurrent.futures.ThreadPoolExecutor() as pool:
            pending = pool.submit(call, 'chat.send', text='stop test', timeout_s=15)
            for _ in range(120):
                if (root / 'opencode-active').exists():
                    break
                time.sleep(.05)
            assert (root / 'opencode-active').exists()
            call('chat.cancel')
            pending.result()
            assert (root / 'opencode-stopped').exists()
        assert call('chat.engine', engine='icarus')['ok']
        ready('icarus')
        assert call('app.usage')['text'] == ''
    finally:
        server.shutdown()
        server.server_close()
        if child.poll() is None:
            child.terminate()
        child.wait(timeout=8)
        control_reservation.close()
