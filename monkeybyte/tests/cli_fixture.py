#!/usr/bin/env python3
"""Scripted KAP and Codex servers driving the actual desktop MCP relay."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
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
    names = {x['name'] for x in rpc('tools/list', 2, {})['tools']}
    assert {'app_ui_control', 'brain', 'vault', 'web_fetch', 'web_search',
            'editor_open', 'browser_open', 'editor_selection', 'workspace_info'} <= names
    assert ('editor_replace_selection' in names) == writable


def exercise(workspace, writable):
    assert 'error' in call('vault', action='get', name='anything')
    assert 'error' in call('app_ui_control', command='chat.clear')
    assert 'error' in call('web_search', query='').get('status', '')
    assert 'error' not in call('brain', action='list')
    assert call('workspace_info')['cwd'] == workspace
    assert 'error' in call('editor_open', path='../outside.txt')
    assert call('editor_open', path='hello.txt', line=1)['ok']
    selection = call('editor_selection')
    assert selection['text'] == 'Héllo'
    if writable:
        edit = {key: selection[key] for key in
                ['path', 'revision', 'start_line', 'start_col', 'end_line', 'end_col']}
        assert call('editor_replace_selection', **edit, text='Edited')['ok']
        assert 'error' in call('editor_replace_selection', **edit, text='Stale')


class Kap(http.server.BaseHTTPRequestHandler):
    active = False
    text = 'RESTORED'
    steering = False
    outcome = 'completed'

    def reply(self, data):
        self.send_response(200)
        self.end_headers()
        self.wfile.write(json.dumps(dict(code=0, data=data)).encode())

    def session(self):
        return dict(id='x', cwd=str(Path.home()/'project'), activity='turn' if Kap.active else 'idle',
                    last_turn_outcome=Kap.outcome)

    def do_GET(self):
        assert self.headers['Authorization'] == 'Bearer fixture'
        if self.path == '/api/v1/models':
            self.reply(dict(items=[dict(model='fixture', support_efforts=['low'])]))
        elif self.path == '/api/v1/config':
            self.reply(dict(default_model='fixture'))
        elif self.path == '/api/v1/sessions/x':
            self.reply(self.session())
        elif self.path.startswith('/api/v1/sessions/x/agents/main/turns?'):
            turns = [] if not Kap.text else [dict(ordinal=0, status='ended', items=[
                dict(type='assistant_message', item_id='item', text=Kap.text)])]
            self.reply(dict(turns=turns, has_more=False))
        else:
            raise AssertionError(self.path)

    def do_POST(self):
        assert self.headers['Authorization'] == 'Bearer fixture'
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        if self.path == '/api/v1/sessions':
            assert body['agent_config']['permission_mode'] == 'manual'
            cfg = json.loads((Path(os.environ['KIMI_CODE_HOME'])/'mcp.json').read_text())
            connect(cfg['mcpServers']['monkeybyte'], True)
            Kap.text = ''
            self.reply(self.session())
        elif self.path.endswith('/prompts'):
            Kap.active = True
            Kap.steering = False
            self.reply(dict(status='running'))
        elif self.path.endswith('/steer'):
            assert Kap.active and 'correct' in body['content'][0]['text']
            Kap.steering = True
            self.reply(dict(status='running'))
        elif self.path.endswith(':wait'):
            if Kap.steering:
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
            self.reply({})
        else:
            raise AssertionError(self.path)


if sys.argv[1] == 'web':
    assert sys.argv[2:] == ['--json', '--host', '127.0.0.1', '--port', '0']
    with http.server.HTTPServer(('127.0.0.1', 0), Kap) as server:
        emit(origin=f'http://127.0.0.1:{server.server_port}', token='fixture', kimi_agent_protocol_version='1.0.0')
        server.serve_forever()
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
    elif method == 'thread/start':
        workspace = args['cwd']
        connect(tomllib.loads(sys.argv[-1])['mcp_servers']['monkeybyte'], False)
        emit(id=number, result=dict(thread=dict(id='x'), sandbox=dict(type='readOnly'), cwd=workspace))
    elif method == 'turn/start':
        emit(id=number, result=dict(turn=dict(id='turn')))
        exercise(workspace, False)
        emit(method='item/agentMessage/delta', params=dict(threadId='x', turnId='turn', delta='WORKS'))
        emit(method='turn/completed', params=dict(threadId='x', turn=dict(id='turn', status='completed')))
    else:
        raise AssertionError(method)
