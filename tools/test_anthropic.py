import http.client, json, sqlite3, os, socket, sys, time

# Anthropic-protocol node verification:
#  - gateway accepts Anthropic-native /v1/messages and forwards to {base}/v1/messages
#  - gateway also accepts OpenAI /v1/chat/completions and adapts it to the
#    Anthropic node (path + x-api-key), returning the upstream body verbatim
#  - tokens from Anthropic's usage fields land in the log/node totals
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18100
AMODEL = 'deepseek-chat-anthropic'

ok = True
def check(name, cond, detail=''):
    global ok
    if not cond: ok = False
    print(f'  [{"PASS" if cond else "FAIL"}] {name}' + (f'  {detail}' if detail else ''))

c = sqlite3.connect(P, timeout=10); c.execute('DELETE FROM requests'); c.commit(); c.close()

print('=== 1. Anthropic-native POST /v1/messages ===')
st = None; body = ''
try:
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=120)
    c.request('POST', '/v1/messages', body=json.dumps({
        'model': AMODEL, 'max_tokens': 32,
        'messages': [{'role': 'user', 'content': 'Say hi in one word.'}]}),
        headers={'Content-Type': 'application/json'})
    r = c.getresponse(); st = r.status; body = r.read().decode('utf-8', 'replace')
    c.close()
except Exception as e:
    body = f'{type(e).__name__}: {e}'
print('   status:', st, '|', body[:220])
check('status 200', st == 200, f'got {st}')
if st == 200:
    j = json.loads(body)
    check('type == message', j.get('type') == 'message', str(j.get('type')))
    check('has content blocks', isinstance(j.get('content'), list))
    check('usage has input/output_tokens',
          'input_tokens' in j.get('usage', {}) and 'output_tokens' in j.get('usage', {}),
          str(j.get('usage'))[:90])

print()
print('=== 2. OpenAI /v1/chat/completions routed to the Anthropic node ===')
st2 = None; body2 = ''
try:
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=120)
    c.request('POST', '/v1/chat/completions', body=json.dumps({
        'model': AMODEL, 'max_tokens': 32,
        'messages': [{'role': 'user', 'content': 'Say hi in one word.'}]}),
        headers={'Content-Type': 'application/json'})
    r = c.getresponse(); st2 = r.status; body2 = r.read().decode('utf-8', 'replace')
    c.close()
except Exception as e:
    body2 = f'{type(e).__name__}: {e}'
print('   status:', st2, '|', body2[:220])
check('status 200', st2 == 200, f'got {st2}')
check('no TLS / plain-HTTP error', 'HTTPS port' not in body2 and 'plain HTTP' not in body2)

print()
print('=== 3. Anthropic streaming (POST /v1/messages, stream=true) ===')
s = socket.create_connection(('127.0.0.1', PORT), timeout=120)
sb = json.dumps({'model': AMODEL, 'max_tokens': 64, 'stream': True,
                 'messages': [{'role': 'user', 'content': 'Count 1 to 3.'}]})
s.sendall(('POST /v1/messages HTTP/1.1\r\nHost: x\r\n'
           'Content-Type: application/json\r\n'
           f'Content-Length: {len(sb)}\r\n\r\n' + sb).encode())
s.settimeout(120)
raw = b''; t0 = time.time()
try:
    while time.time() - t0 < 110:
        d = s.recv(65536)
        if not d: break
        raw += d
        if b'message_stop' in d: break
except Exception as e:
    print('   recv:', type(e).__name__, e)
s.close()
txt = raw.decode('utf-8', 'replace')
print(f'   {len(raw)} bytes in {time.time()-t0:.1f}s')
for ev in ['message_start', 'content_block_delta', 'message_delta', 'message_stop']:
    check(f'event {ev}', ev in txt)

print()
print('=== 4. token accounting ===')
time.sleep(1.2)
c = sqlite3.connect(P, timeout=10)
rows = list(c.execute("SELECT model,upstream_model,node_name,status,stream,finished,"
                      "prompt_tokens,completion_tokens FROM requests ORDER BY ts"))
tot = list(c.execute("SELECT node_name,SUM(prompt_tokens),SUM(completion_tokens),COUNT(*) "
                     "FROM requests WHERE node_id>0 GROUP BY node_id"))
c.close()
for r in rows:
    print(f'   row: client={r[0]!r} upstream={r[1]!r} node={r[2]!r} status={r[3]} '
          f'stream={r[4]} finished={r[5]} tokens={r[6]}/{r[7]}')
for t in tot:
    print(f'   node totals: {t}')
check('calls logged', len(rows) >= 3, f'{len(rows)} rows')
check('all succeeded', all(r[3] == 200 for r in rows), str([r[3] for r in rows]))
check('routed to anthropic node', any('anthropic' in (r[2] or '') for r in rows),
      str([r[2] for r in rows]))
check('tokens recorded', any((r[6] or 0) > 0 for r in rows),
      str([(r[6], r[7]) for r in rows]))
check('stream row finalised', all(r[5] == 1 for r in rows), str([r[5] for r in rows]))

print()
print('RESULT:', 'ALL PASS' if ok else 'SOME FAILURES')
sys.exit(0 if ok else 1)
