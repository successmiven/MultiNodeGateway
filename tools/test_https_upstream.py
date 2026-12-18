import http.client, json, sqlite3, os, socket, sys, time

# Verify a remote HTTPS upstream now works through the gateway (previously the
# client spoke plain HTTP to port 443 -> "plain HTTP request was sent to HTTPS
# port"). Tests both non-streaming and streaming, plus token accounting.
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18100
MODEL = 'spark-x2.5-4b'

ok = True
def check(name, cond, detail=''):
    global ok
    if not cond: ok = False
    print(f'  [{"PASS" if cond else "FAIL"}] {name}' + (f'  {detail}' if detail else ''))

c = sqlite3.connect(P, timeout=10); c.execute('DELETE FROM requests'); c.commit(); c.close()

print(f'=== non-streaming via https node (model={MODEL}) on :{PORT} ===')
st = None; body = ''
try:
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=120)
    c.request('POST', '/v1/chat/completions', body=json.dumps({
        'model': MODEL,
        'messages': [{'role': 'user', 'content': 'Say hello in one short sentence.'}],
        'max_tokens': 60}), headers={'Content-Type': 'application/json'})
    r = c.getresponse(); st = r.status; body = r.read().decode('utf-8', 'replace')
    c.close()
except Exception as e:
    body = f'{type(e).__name__}: {e}'
print('   status:', st)
print('   body  :', body[:200])
check('non-streaming 200', st == 200, f'got {st}')
if st == 200:
    j = json.loads(body)
    # The winning node may speak either protocol (routing is by priority), so
    # accept OpenAI's "choices" or Anthropic's "content" envelope.
    check('valid completion envelope', 'choices' in j or 'content' in j,
          'OpenAI' if 'choices' in j else 'Anthropic')
    check('no TLS error in body', 'HTTPS port' not in body and 'plain HTTP' not in body)

print()
print(f'=== streaming via https node on :{PORT} ===')
s = socket.create_connection(('127.0.0.1', PORT), timeout=120)
sb = json.dumps({'model': MODEL,
                 'messages': [{'role': 'user', 'content': 'Count from 1 to 5.'}],
                 'max_tokens': 200, 'stream': True})
s.sendall(('POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n'
           'Content-Type: application/json\r\n'
           f'Content-Length: {len(sb)}\r\n\r\n' + sb).encode())
s.settimeout(120)
raw = b''
t0 = time.time()
try:
    while time.time() - t0 < 110:
        d = s.recv(65536)
        if not d:
            break
        raw += d
        # OpenAI ends with [DONE]; Anthropic ends with message_stop.
        if b'[DONE]' in d or b'message_stop' in d:
            break
except Exception as e:
    print('   recv:', type(e).__name__, e)
s.close()
print(f'   {len(raw)} bytes in {time.time()-t0:.1f}s')
check('stream got SSE', b'text/event-stream' in raw)
check('stream got data chunks', b'data:' in raw)
check('stream reached a terminal event',
      b'[DONE]' in raw or b'message_stop' in raw, f'{len(raw)} bytes')

print()
print('=== token accounting ===')
time.sleep(1.0)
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
check('both calls logged', len(rows) >= 2, f'{len(rows)} rows')
check('all succeeded', all(r[3] == 200 for r in rows), str([r[3] for r in rows]))
# Whatever node won, it must be an HTTPS one and the request must not have been
# sent as plain HTTP to a TLS port.
check('routed to an https node',
      all('xf-yun' in (r[2] or '') or 'anthropic' in (r[2] or '') or 'deepseek' in (r[2] or '')
          for r in rows),
      str([r[2] for r in rows]))
check('no plain-HTTP-to-HTTPS error', 'HTTPS port' not in body,
      body[:80] if 'HTTPS port' in body else '')
check('tokens recorded', any((r[6] or 0) > 0 for r in rows) or any((r[7] or 0) > 0 for r in rows),
      str([(r[6], r[7]) for r in rows]))

print()
print('RESULT:', 'ALL PASS' if ok else 'SOME FAILURES')
sys.exit(0 if ok else 1)
