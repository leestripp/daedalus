#!/usr/bin/env python3
"""Scripted ACP and Codex children. Exercise the real desktop MCP relay."""
import json
import os
import subprocess
import sys
import tomllib

acp = sys.argv[1] == 'acp'


def emit(**fields):
    if acp:
        fields['jsonrpc'] = '2.0'
    print(json.dumps(fields), flush=True)


def rpc(method, number, params):
    msg = dict(jsonrpc='2.0', method=method, id=number, params=params)
    print(json.dumps(msg), file=relay.stdin, flush=True)
    return json.loads(relay.stdout.readline())['result']


def call(name, /, **arguments):
    result = rpc('tools/call', 3, dict(name=name, arguments=arguments))
    return json.loads(result['content'][0]['text'])


for line in sys.stdin:
    msg = json.loads(line)
    method, args, number = msg['method'], msg['params'], msg.get('id')
    if acp:
        assert msg['jsonrpc'] == '2.0'
    if method == 'initialize':
        emit(id=number, result=dict(protocolVersion=1, agentCapabilities={}))
    elif method == 'initialized':
        continue
    elif method == 'model/list':
        emit(id=number, result=dict(data=[dict(model='fixture', isDefault=True,
             supportedReasoningEfforts=[dict(reasoningEffort='low')])]))
    elif method == 'session/new' and not args['mcpServers']:
        options = [dict(id='model', currentValue='fixture', options=[dict(value='fixture')]),
                   dict(id='thinking', options=[dict(value='low')])]
        emit(id=number, result=dict(sessionId='tmp', configOptions=options))
    elif method == 'session/load':
        assert args['sessionId'] == 'x'
        for who, text in [('user', 'restored question'), ('agent', 'RESTORED')]:
            emit(method='session/update', params=dict(sessionId='x', update=dict(
                sessionUpdate=who+'_message_chunk', content=dict(type='text', text=text))))
        emit(id=number, result={})
    elif method in ['session/new', 'thread/start']:
        workspace = args['cwd']
        cfg = args['mcpServers'][0] if acp else tomllib.loads(sys.argv[-1])['mcp_servers']['monkeybyte']
        relay = subprocess.Popen([cfg['command']] + cfg['args'], stdin=-1, stdout=-1, text=True)
        rpc('initialize', 1, {'protocolVersion': '2025-06-18'})
        names = {x['name'] for x in rpc('tools/list', 2, {})['tools']}
        assert {'app_ui_control', 'brain', 'vault', 'web_fetch', 'web_search',
                'editor_open', 'browser_open', 'editor_selection', 'workspace_info'} <= names
        assert ('editor_replace_selection' in names) == acp
        if acp:
            emit(id=number, result=dict(sessionId='x'))
        else:
            emit(id=number, result=dict(thread=dict(id='x'), sandbox=dict(type='readOnly'), cwd=workspace))
    elif method in ['session/prompt', 'turn/start']:
        if not acp:
            emit(id=number, result=dict(turn=dict(id='turn')))
        assert 'error' in call('vault', action='get', name='anything')
        assert 'error' in call('app_ui_control', command='chat.clear')
        assert 'error' in call('web_search', query='').get('status', '')
        assert 'error' not in call('brain', action='list')
        assert call('workspace_info')['cwd'] == workspace
        assert 'error' in call('editor_open', path='../outside.txt')
        assert call('editor_open', path='hello.txt', line=1)['ok']
        selection = call('editor_selection')
        assert selection['text'] == 'Héllo'
        if acp:
            edit = {key: selection[key] for key in
                    ['path', 'revision', 'start_line', 'start_col', 'end_line', 'end_col']}
            assert call('editor_replace_selection', **edit, text='Edited')['ok']
            assert 'error' in call('editor_replace_selection', **edit, text='Stale')
            emit(method='session/update', params=dict(sessionId='x', update=dict(
                sessionUpdate='agent_message_chunk', content=dict(type='text', text='WORKS'))))
            emit(id=number, result=dict(stopReason='end_turn'))
        else:
            emit(method='item/agentMessage/delta', params=dict(threadId='x', turnId='turn', delta='WORKS'))
            emit(method='turn/completed', params=dict(threadId='x', turn=dict(id='turn', status='completed')))
    else:
        raise AssertionError(method)
