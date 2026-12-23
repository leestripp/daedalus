#!/usr/bin/env python3
"""Scripted KAP and Codex servers driving the actual desktop MCP relay."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import sqlite3
import threading
import time
import tomllib


def emit(**fields):
    print(json.dumps(fields), flush=True)


def rpc(method, number, params):
    msg = dict(jsonrpc='2.0', method=method, id=number, params=params)
    print(json.dumps(msg), file=relay.stdin, flush=True)
    return json.loads(relay.stdout.readline())['result']


def call(name, /, **arguments):
    result = rpc('tools/call', 3, dict(name=name, arguments=arguments))
    return json.loads(result['content'][0]['text'])


def connect(cfg, writable):
    global relay
    relay = subprocess.Popen([cfg['command']] + cfg['args'], stdin=-1, stdout=-1, text=True)
    rpc('initialize', 1, {'protocolVersion': '2025-06-18'})
    catalog = {x['name']: x for x in rpc('tools/list', 2, {})['tools']}
    names = set(catalog)
    actions = catalog['vault']['inputSchema']['properties']['action']['enum']
    assert {'store', 'edit', 'get', 'delete'} <= set(actions)
    assert {'app_ui_control', 'show_media', 'brain', 'vault', 'web_fetch', 'web_search',
            'editor_open', 'browser_open', 'editor_selection', 'workspace_info'} <= names
    assert ('editor_replace_selection' in names) == writable


if Path(sys.argv[0]).name == 'opencode':
    import base64
    if '--version' in sys.argv:
        print('1.19.6')
        sys.exit()
    assert sys.argv[1:] == ['serve', '--hostname', '127.0.0.1', '--port', '0']
    password = os.environ['OPENCODE_SERVER_PASSWORD']
    auth = 'Basic ' + base64.b64encode(('opencode:' + password).encode()).decode()
    config = json.loads(os.environ['OPENCODE_CONFIG_CONTENT'])
    history = Path.home() / 'opencode-history'
    events = json.loads(history.read_text()) if history.exists() else []

    def record(kind, **data):
        events.append(dict(type='session.next.' + kind, data=data, durable=dict(seq=len(events)+1)))
        history.write_text(json.dumps(events))

    class OpenCode(http.server.BaseHTTPRequestHandler):
        def handle_api(self):
            assert self.headers['Authorization'] == auth
            path, _, query = self.path.partition('?')
            data = []
            if path == '/api/model':
                data = [dict(id='fixture', providerID='local', api=dict(type='aisdk'))]
            elif path in ('/api/session', '/api/session/ses_fixture'):
                data = dict(id='ses_fixture', location=dict(directory=os.getcwd()),
                            model=dict(id='fixture', providerID='local'))
            elif path.endswith('/prompt'):
                body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
                mode = body['delivery']
                data = dict(id='msg_' + mode)
                record('prompted', messageID=data['id'], prompt=body['prompt'])
                if mode == 'queue':
                    cmd = config['mcp']['monkeybyte']['command']
                    connect(dict(command=cmd[0], args=cmd[1:]), True)
                    record('step.started')
                    (Path.home() / 'opencode-active').touch()
                else:
                    assert mode == 'steer' and body['prompt']['text'] == 'change direction'
                    record('text.ended', text='STEERING VERIFIED')
                    record('step.ended', finish='stop')
            elif path.endswith('/history'):
                data = events[int(query.split('after=')[1]):]
            elif path.endswith('/interrupt'):
                (Path.home() / 'opencode-stopped').touch()
            else:
                assert path.endswith(('/question', '/permission'))
            self.send_response(200)
            self.end_headers()
            self.wfile.write(json.dumps(dict(data=data)).encode())

        do_GET = do_POST = handle_api

    server = http.server.HTTPServer(('127.0.0.1', 0), OpenCode)
    print(f'opencode server listening on http://127.0.0.1:{server.server_port}', flush=True)
    server.serve_forever()


class Page(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/jump':
            self.send_response(302)
            self.send_header('Location', '/fixture')
            self.end_headers()
            return
        self.send_response(200)
        self.send_header('Content-Type', 'text/html')
        self.end_headers()
        self.wfile.write(b'<main><h1>Local</h1><button id="ready">Ready</button></main>')


def exercise_page():
    with http.server.ThreadingHTTPServer(('127.0.0.1', 0), Page) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        url = f'http://127.0.0.1:{server.server_port}/fixture'
        try:
            pages = call('web_fetch_many', urls=[url, url.replace('fixture', 'jump')],
                         selector='main', format='markdown')['pages']
            assert len(pages) == 2
            for page in pages:
                assert page['http_status'] == 200 and page['final_url'] == url, page
                assert '# Local' in page['text']
            tab = call('browser_open', url=url)['id']
            assert any(t['id'] == tab for t in call('browser_list')['tabs'])
            result = call('browser_wait', tab=tab, selector='#ready', text='Ready')
            assert result.get('ready'), result
            assert call('browser_snapshot', tab=tab)['elements'][0]['id'] == 'ready'
            image = rpc('tools/call', 4, dict(name='browser_screenshot', arguments=dict(tab=tab)))
            assert image['content'][0]['data'].startswith('iVBOR')
            assert call('app_ui_control', command='browser.close', args={'url': tab})['ok']
        finally:
            server.shutdown()


def exercise(workspace, writable):
    assert 'error' in call('vault', action='store', name='anything', fields={'bad': 42})
    assert 'error' in call('app_ui_control', command='chat.clear')
    assert 'error' in call('web_search', query='').get('status', '')
    assert 'error' not in call('brain', action='list')
    assert call('workspace_info')['cwd'] == workspace
    assert 'error' in call('show_media', path='../outside.txt')
    assert call('show_media', path='preview.png', title='Preview fixture')['presented']
    if writable:
        subprocess.run(['git','init','-q',workspace],check=True)
        subprocess.run(['git','-C',workspace,'add','hello.txt'],check=True)
        subprocess.run(['git','-C',workspace,'-c','user.name=Fixture','-c','user.email=fixture@example.invalid',
                        'commit','-qm','baseline'],check=True)
    context = call('workspace_info', include=['all'])
    assert context['name'] == 'project' and not context['permissions']['allow_layout'], context
    caps = call('monkeybyte_info')
    assert 'editor_read' in caps['tools'], caps
    assert caps['catalog_version'] == 2 and 'panel.width' not in caps['commands'], caps
    assert ('browser.eval' in caps['commands']) == writable
    assert 'terminal.send' not in caps['commands']
    assert 'error' in call('app_ui_control', command='panel.width', args={'width': 420})
    assert 'error' in call('app_ui_control', command='layout.restore')
    assert 'error' in call('web_fetch_many', urls=[])
    if writable:
        # Exercise opt-in layout changes against the isolated Xvfb test profile.
        with sqlite3.connect(Path.home() / 'data/daedalus/daedalus.db') as db:
            db.execute("insert or replace into kv_settings(key,value) values('desktop.allow_layout','1')")
        assert call('app_ui_control', command='layout.snapshot', args={'name': 'before'})['name'] == 'before'
        assert call('app_ui_control', command='panel.width', args={'width': 320})['ok']
        time.sleep(.1)
        assert call('app_ui_control', command='panel.width', args={'target': 'chat', 'width': 280})['ok']
        time.sleep(.1)
        assert call('app_ui_control', command='layout.restore', args={'name': 'before'})['ok']
        time.sleep(.1)
        assert call('app_ui_control', command='layout.snapshot', args={'name': 'after'})['name'] == 'after'
        layouts = call('app_ui_control', command='layout.list')['layouts']
        assert layouts['before'] == layouts['after'], layouts
        assert call('app_ui_control', command='layout.lock')['locked']
        assert 'error' in call('app_ui_control', command='layout.restore', args={'name': 'before'})
        exercise_page()
        assert call('app_ui_control', command='layout.snapshot', args={'name': 'test'})['name'] == 'test'
        assert 'test' in call('app_ui_control', command='layout.list')['layouts']
        note = call('brain', action='capture', title='Fixture', body='unique needle', tags=['fixture'], project='current')
        nid = note['id']
        read = call('brain', action='read', id=nid)
        hits = call('brain', action='search', query='needle', project='current', tags=['fixture'])
        assert any(row['id'] == nid for row in hits['results']), hits
        assert call('brain', action='stats', project='current')['tags']['fixture'] >= 1
        assert call('brain', action='read_many', ids=[nid])['notes'][0]['revision'] == read['revision']
        assert call('brain', action='patch', id=nid, revision=read['revision'], old_text='needle', text='replacement')['status']=='ok'
        assert call('brain', action='update', id=nid, revision=read['revision'], body='lost')['code']=='stale_revision'
        assert 'replacement' in call('brain', action='read', id=nid)['body']
        linked = call('brain', action='capture', title='Other', body=f'[[{nid}]]', project='current')['id']
        assert nid in call('brain', action='links', id=linked)['links']
        assert call('brain', action='related', id=nid)['notes'][0]['id'] == linked
        assert call('brain', action='duplicates', title='Fixture')['count'] >= 1
        assert call('brain', action='tags')['tags']['fixture'] == 1
        assert call('brain', action='recent', limit=1)['truncated']
        assert call('brain', action='list', offset=1, compact=True)['count'] >= 1
        assert call('brain', action='delete', id=linked)['status']=='ok'
        assert call('brain', action='delete', id=nid)['status']=='ok'
    else:
        assert 'error' in call('brain', action='patch')
        assert 'count' in call('brain', action='stats')
    assert 'error' in call('editor_open', path='../outside.txt')
    assert call('editor_open', path='hello.txt', line=1)['ok']
    selection = call('editor_selection')
    assert selection['text'] == 'Héllo'
    assert call('editor_info')['revision'] == selection['revision']
    assert call('editor_list')['files'][0]['active']
    assert call('editor_read', path='hello.txt')['text'] == 'Héllo'
    assert 'error' in call('editor_read', path='../outside.txt')
    assert call('editor_diagnostics')['diagnostics'] == []
    assert call('editor_diff')['diff'] == ''
    if writable:
        edit = {key: selection[key] for key in
                ['path', 'revision', 'start_line', 'start_col', 'end_line', 'end_col']}
        assert call('editor_replace_selection', **edit, text='Edited')['ok']
        assert 'error' in call('editor_replace_selection', **edit, text='Stale')
        assert call('editor_info')['dirty']
        assert '+Edited' in call('editor_diff')['diff']
        assert '+Edited' in call('editor_diff', base='git')['diff']


class Kap(http.server.BaseHTTPRequestHandler):
    active = False
    text = 'RESTORED'
    steering = False
    compacting = False
    outcome = 'completed'
    limit5h = .0122
    ordinal = 0
    post_compact = 0
    goal = None

    def reply(self, data):
        self.send_response(200)
        self.end_headers()
        self.wfile.write(json.dumps(dict(code=0, data=data)).encode())

    def session(self):
        return dict(id='x', cwd=str(Path.home()/'project'), activity='turn' if Kap.active else 'idle',
                    last_turn_outcome=Kap.outcome)

    def do_GET(self):
        assert self.headers['Authorization'] == 'Bearer fixture'
        if self.path == '/api/v1/ws':
            import base64, hashlib
            key = self.headers['Sec-WebSocket-Key'] + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11'
            self.protocol_version = 'HTTP/1.1'
            self.send_response(101)
            self.send_header('Upgrade', 'websocket')
            self.send_header('Connection', 'Upgrade')
            self.send_header('Sec-WebSocket-Accept', base64.b64encode(hashlib.sha1(key.encode()).digest()).decode())
            self.end_headers()
            self.connection.settimeout(3)
            opcode, size = self.rfile.read(2)
            assert opcode == 129 and size & 128
            size &= 127
            if size == 126:
                size = int.from_bytes(self.rfile.read(2),'big')
            mask = self.rfile.read(4)
            msg = json.loads(bytes(b ^ mask[i%4] for i,b in enumerate(self.rfile.read(size))))
            assert msg['type'] == 'subscribe' and msg['session_id'] == 'x'
            data = json.dumps(dict(type='goal', session_id='x', agent_id='main', goal=Kap.goal)).encode()
            self.wfile.write(bytes([129,126])+len(data).to_bytes(2,'big')+data if len(data)>=126 else bytes([129,len(data)])+data)
            self.close_connection = True
        elif self.path == '/api/v1/models':
            self.reply(dict(items=[dict(model='fixture', support_efforts=['low'])]))
        elif self.path == '/api/v1/oauth/usage':
            quota = dict(limit5h=dict(usedRatio=Kap.limit5h, resetAt='2099-01-01T04:00:00Z'),
                         limit7d=dict(usedRatio=.6, resetAt='2099-01-03T04:00:00Z'),
                         monthCode=dict(usedRatio=.95), monthTotal=dict(usedRatio=.25))
            self.reply(dict(kind='ok', quota=dict(usages=quota)))
        elif self.path == '/api/v1/config':
            self.reply(dict(default_model='fixture'))
        elif self.path in ('/api/v1/sessions/x/skills', '/api/v1/sessions/branch/skills'):
            self.reply(dict(skills=[dict(name='fixture-skill', description='Kimi skill')]))
        elif self.path == '/api/v1/sessions/branch':
            self.reply({**self.session(), 'id': 'branch'})
        elif self.path == '/api/v1/sessions/x':
            self.reply(self.session())
        elif self.path.startswith('/api/v1/sessions/x/agents/main/turns?'):
            turns = [] if not Kap.text else [dict(ordinal=Kap.ordinal, status='ended',
                usage=dict(input_other=40000, output=5000),
                steps=[dict(index=2, usage=dict(input_other=200, input_cache_read=400,
                                               input_cache_creation=20, output=100))], items=(
                [dict(type='assistant_message', item_id='item', text=Kap.text)] +
                ([dict(type='tool_call', item_id='tool-kimi', name='fixture_tool', status='ended',
                       outcome='completed', input=dict(query='fixture'), output='fixture output')]
                 if Kap.text == 'WORKS' else []) +
                ([dict(type='tool_call', item_id='goal', name='UpdateGoal', status='ended',
                       outcome='completed', input=dict(status='complete'), output='done')]
                 if Kap.text == 'GOAL DONE' else [])))]
            self.reply(dict(turns=turns, has_more=False))
        else:
            raise AssertionError(self.path)

    def do_POST(self):
        assert self.headers['Authorization'] == 'Bearer fixture'
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        if self.path == '/api/v1/sessions':
            time.sleep(.6)  # Allow steering before the session is ready.
            assert body['agent_config']['permission_mode'] == 'yolo'
            cfg = json.loads((Path(os.environ['KIMI_CODE_HOME'])/'mcp.json').read_text())
            connect(cfg['mcpServers']['monkeybyte'], True)
            Kap.text = ''
            self.reply(self.session())
        elif self.path.endswith('/profile') and 'goal_objective' in body['agent_config']:
            Kap.goal = dict(objective=body['agent_config']['goal_objective'], status='active')
            self.reply(self.session())
        elif self.path.endswith('/profile'):
            assert body['agent_config']['permission_mode'] == 'yolo'
            self.reply(self.session())
        elif self.path.endswith('/prompts'):
            assert 'test' in body['content'][0]['text']
            if body['content'][0]['text'] == 'test goal':
                assert Kap.goal['objective'] == 'test goal'
                Kap.goal = None
                Kap.ordinal += 1
                Kap.text = 'GOAL DONE'
                self.reply(dict(status='running'))
                return
            if 'interrupt test' in body['content'][0]['text']:
                Kap.limit5h = .25
            if body['content'][0]['text'] == 'test after compact':
                Kap.post_compact = 2
                Kap.active = False
            else:
                Kap.active = True
            Kap.steering = False
            self.reply(dict(status='running'))
        elif self.path.endswith('/steer'):
            assert Kap.active and 'correct' in body['content'][0]['text']
            Kap.steering = True
            self.reply(dict(status='running'))
        elif self.path.endswith(':fork'):
            assert self.path == '/api/v1/sessions/x:fork'
            self.reply({**self.session(), 'id': 'branch'})
        elif self.path.endswith(':compact'):
            assert body == {}
            Kap.active = True
            Kap.compacting = True
            self.reply(dict(accepted_as='compact'))
        elif self.path.endswith(':wait'):
            if Kap.post_compact:
                Kap.post_compact -= 1
                if not Kap.post_compact:
                    Kap.ordinal += 1
                    Kap.text = 'AFTER COMPACT'
            elif Kap.compacting:
                Kap.active = False
                Kap.compacting = False
                Kap.outcome = 'completed'
            elif Kap.steering:
                exercise(self.session()['cwd'], True)
                Kap.text = 'WORKS'
                Kap.active = False
                Kap.steering = False
            else:
                time.sleep(.1)
            self.reply(dict(session=self.session(), pending_interactions=[]))
        elif self.path.endswith(':cancel'):
            Kap.active = False
            Kap.outcome = 'interrupted'
            Kap.limit5h = .0122
            self.reply({})
        else:
            raise AssertionError(self.path)


if sys.argv[1] == 'web':
    assert sys.argv[2:] == ['--json', '--host', '127.0.0.1', '--port', '0']
    with http.server.HTTPServer(('127.0.0.1', 0), Kap) as server:
        emit(origin=f'http://127.0.0.1:{server.server_port}', token='fixture', kimi_agent_protocol_version='1.0.0')
        # A failed desktop assertion can terminate the parent before the
        # CLI teardown. Do not keep CTest's output pipe open in that case.
        parent = os.getppid()
        server.timeout = .25
        while parent != 1 and os.getppid() == parent:
            server.handle_request()
    sys.exit()

for line in sys.stdin:
    msg = json.loads(line)
    method, args, number = msg['method'], msg['params'], msg.get('id')
    if method == 'initialize':
        emit(id=number, result={})
    elif method == 'initialized':
        continue
    elif method == 'model/list':
        emit(id=number, result=dict(data=[dict(model='fixture', isDefault=True,
             supportedReasoningEfforts=[dict(reasoningEffort='low')])]))
    elif method == 'account/rateLimits/read':
        window = dict(usedPercent=20, windowDurationMins=10080, resetsAt=4070908800)
        emit(id=number, result=dict(rateLimits=dict(limitId='codex', primary=window, secondary=None)))
    elif method == 'thread/goal/get':
        emit(id=number,result=dict(goal=None))
    elif method == 'thread/goal/set':
        assert args['origin']=='user' and args['objective']=='test goal'
        emit(id=number,result=dict(goal=dict(status='active',objective='test goal')))
        emit(method='turn/started',params=dict(threadId='x',turn=dict(id='auto')))
        emit(method='thread/goal/updated',params=dict(threadId='x',goal=dict(status='complete',objective='test goal')))
        emit(method='turn/completed',params=dict(threadId='x',turn=dict(id='auto',status='completed')))
    elif method == 'thread/start':
        assert 'threadId' not in args
        workspace = args['cwd']
        connect(tomllib.loads(sys.argv[-1])['mcp_servers']['monkeybyte'], False)
        emit(id=number, result=dict(thread=dict(id='x'), sandbox=dict(type='readOnly'), cwd=workspace))
    elif method == 'skills/list':
        assert args['cwds'] == [workspace]
        emit(id=number, result=dict(data=[dict(skills=[dict(name='fixture-skill', description='Codex skill')])]))
    elif method == 'thread/fork':
        assert args['threadId'] == 'x'
        emit(id=number, result=dict(thread=dict(id='branch'), cwd=workspace))
    elif method == 'thread/read':
        tid = args['threadId']
        if tid == 'missing':
            code = -32000 if (Path.home() / 'read-error').exists() else -32600
            emit(id=number, error=dict(code=code, message='thread not loaded: missing'))
        else:
            assert tid in ('branch', 'x')
            emit(id=number, result=dict(thread=dict(id=tid, cwd=str(Path.home()/'project'), turns=[])))
    elif method == 'thread/resume':
        assert args['threadId'] == 'branch'
        workspace = args['cwd']
        emit(id=number, result=dict(thread=dict(id='branch'), sandbox=dict(type='readOnly'), cwd=workspace))
    elif method == 'review/start':
        assert args == dict(threadId='x', target=dict(type='uncommittedChanges'))
        emit(id=number, result=dict(turn=dict(id='review'), reviewThreadId='x'))
        emit(method='item/completed', params=dict(threadId='x', turnId='review',
             item=dict(type='exitedReviewMode', review='Review completed')))
        emit(method='item/completed', params=dict(threadId='x', turnId='review',
             item=dict(type='agentMessage', text='Review completed')))
        emit(method='turn/completed', params=dict(threadId='x', turn=dict(id='review', status='completed')))
    elif method == 'thread/compact/start':
        assert args == dict(threadId='x')
        emit(id=number, result={})
        emit(method='turn/started', params=dict(threadId='x', turn=dict(id='compact', status='inProgress')))
        if os.getenv('TEST_COMMANDS'):
            (Path.home() / 'compacting').touch()
            for _ in range(100):
                if (Path.home() / 'continue').exists():
                    break
                time.sleep(.05)
        item = dict(id='compact-item', type='contextCompaction')
        emit(method='item/started', params=dict(threadId='x', turnId='compact', item=item))
        emit(method='item/completed', params=dict(threadId='x', turnId='compact', item=item))
        emit(method='turn/completed', params=dict(threadId='x', turn=dict(id='compact', status='completed')))
    elif method == 'turn/start':
        assert args['input'][0]['text'] != '/compact'
        if os.getenv('TEST_COMMANDS'):
            with (Path.home() / 'corrections').open('a') as log:
                log.write(args['input'][0]['text'])
        emit(id=number, result=dict(turn=dict(id='turn')))
        exercise(workspace, False)
        for status in ('inProgress', 'completed'):
            emit(method='turn/plan/updated', params=dict(threadId='x', turnId='turn',
                 plan=[dict(step='Generate image', status=status)]))
        emit(method='item/completed', params=dict(threadId='x', turnId='turn',
             item=dict(id='activity', type='subAgentActivity', kind='completed',
                       agentThreadId='worker', agentPath='studio')))
        emit(method='item/completed', params=dict(threadId='x', turnId='turn',
             item=dict(id='gen', type='imageGeneration', status='completed',
                       savedPath=str(Path(workspace)/'generated.png'), result='invalid')))
        emit(method='account/rateLimits/updated', params=dict(rateLimits=dict(
            limitId='codex', primary=dict(usedPercent=22, windowDurationMins=10080, resetsAt=4070908800))))
        emit(method='thread/tokenUsage/updated', params=dict(threadId='x', turnId='turn',
             tokenUsage=dict(total=dict(totalTokens=999999), last=dict(totalTokens=48000, cachedInputTokens=42000))))
        emit(method='thread/tokenUsage/updated', params=dict(threadId='another', turnId='turn',
             tokenUsage=dict(last=dict(totalTokens=1, cachedInputTokens=0))))
        emit(method='item/agentMessage/delta', params=dict(threadId='x', turnId='turn', delta='WORKS'))
        emit(method='turn/completed', params=dict(threadId='x', turn=dict(id='turn', status='completed')))
    else:
        raise AssertionError(method)
