import http.client, json, sqlite3, os, socket, time, sys

PORT = 8787
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')

def post(path, body, timeout=180):
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=timeout)
    try:
        c.request('POST', path, body=json.dumps(body),
                  headers={'Content-Type': 'application/json'})
        r = c.getresponse()
        return r.status, r.read().decode('utf-8', 'replace')
    except Exception as e:
        return None, f'{type(e).__name__}: {e}'
    finally:
        c.close()

ok = True
def check(name, cond, detail=''):
    global ok
    if not cond: ok = False
    print(f'  [{"PASS" if cond else "FAIL"}] {name}' + (f'  {detail}' if detail else ''))

c = sqlite3.connect(P, timeout=10); c.execute('DELETE FROM requests'); c.commit(); c.close()

print('=== 1. POST /v1/responses (non-stream), placeholder model ===')
st, b = post('/v1/responses', {'model': 'gpt-4o',
                               'input': 'Say hello in one short sentence.',
                               'max_output_tokens': 40})
check('status 200', st == 200, f'got {st} {b[:120]}')
if st == 200:
    j = json.loads(b)
    check('object == response', j.get('object') == 'response', str(j.get('object')))
    check('model rewritten to upstream', j.get('model') == 'qwen3.8-27b', str(j.get('model')))
    txt = ''
    for item in j.get('output', []):
        if item.get('type') == 'message':
            for part in item.get('content', []):
                if part.get('type') == 'output_text': txt += part.get('text', '')
    check('has output_text', bool(txt.strip()), repr(txt[:60]))
    u = j.get('usage', {})
    check('usage present (input/output_tokens)',
          'input_tokens' in u and 'output_tokens' in u, str(u)[:80])

print()
print('=== 2. POST /v1/responses (stream) ===')
s = socket.create_connection(('127.0.0.1', PORT), timeout=180)
body = json.dumps({'model': 'placeholder', 'input': 'Count 1 to 3.',
                   'max_output_tokens': 600, 'stream': True})
s.sendall(('POST /v1/responses HTTP/1.1\r\nHost: x\r\n'
           'Content-Type: application/json\r\n'
           f'Content-Length: {len(body)}\r\n\r\n' + body).encode())
s.settimeout(180)
raw = b''; events = []; t0 = time.time(); arrivals = []
# Stop as soon as the stream terminates; the terminal event is
# response.completed on success but response.incomplete when the model hits
# max_output_tokens, so accept either.
while time.time() - t0 < 150:
    try:
        d = s.recv(65536)
    except Exception as e:
        print('  recv error:', type(e).__name__, e)
        break
    if not d:
        break
    arrivals.append(time.time() - t0)
    raw += d
    for line in d.decode('utf-8', 'replace').split('\n'):
        if line.startswith('event:'):
            events.append(line[6:].strip())
    if b'response.completed' in raw or b'response.incomplete' in raw or b'response.failed' in raw:
        break
s.close()
text = raw.decode('utf-8', 'replace')
check('got SSE headers', 'text/event-stream' in text)
check('response.created event', 'response.created' in events, f'{len(events)} events')
check('output_text.delta events', 'response.output_text.delta' in events,
      'reasoning-only stream' if 'response.reasoning_text.delta' in events and
      'response.output_text.delta' not in events else '')
check('terminal event (completed/incomplete)',
      ('response.completed' in events or 'response.incomplete' in events))
check('incremental delivery', len(arrivals) > 4, f'{len(arrivals)} recv calls')

print()
print('=== 3. /v1/chat/completions still works on this upstream? ===')
st, b = post('/v1/chat/completions', {'model': 'x', 'messages': [{'role': 'user', 'content': 'hi'}],
                                      'max_tokens': 4})
print(f'  chat/completions -> {st} (18100 may not implement it)')

print()
print('=== 4. both paths logged with tokens + bodies ===')
time.sleep(1.0)
c = sqlite3.connect(P, timeout=10)
rows = list(c.execute("SELECT model, upstream_model, status, stream, prompt_tokens, "
                      "completion_tokens, length(req_body), length(resp_body) "
                      "FROM requests ORDER BY ts"))
for r in rows:
    print('   client=%-14r upstream=%-12r st=%s stream=%s tok=%s/%s reqlen=%s resplen=%s' % r)
check('responses calls logged', len(rows) >= 2, f'{len(rows)} rows')
if rows:
    nonstream = [r for r in rows if not r[3]]
    stream = [r for r in rows if r[3]]
    check('non-stream call logged', len(nonstream) >= 1)
    check('stream call logged', len(stream) >= 1)
    check('all returned 200', all(r[2] == 200 for r in rows), str([r[2] for r in rows]))
    check('upstream model recorded', all(r[1] == 'qwen3.8-27b' for r in rows),
          str([r[1] for r in rows]))
    check('tokens recorded somewhere', any(r[4] > 0 or r[5] > 0 for r in rows),
          str([(r[4], r[5]) for r in rows]))
    check('request bodies captured', all(r[6] > 0 for r in rows))
    check('response bodies captured', all(r[7] > 0 for r in rows), str([r[7] for r in rows]))
c.close()

print()
print('RESULT:', 'ALL PASS' if ok else 'SOME FAILURES')
sys.exit(0 if ok else 1)
