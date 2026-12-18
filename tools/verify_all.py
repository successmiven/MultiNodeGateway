import sqlite3, os, http.client, json, time, socket, sys

P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8787
KEY = sys.argv[2] if len(sys.argv) > 2 else ''

def conn():
    return sqlite3.connect(P, timeout=10)

def hdrs(auth=True):
    h = {'Content-Type': 'application/json'}
    if KEY and auth:
        h['Authorization'] = 'Bearer ' + KEY
    return h

def req(method, path, body=None, auth=True, timeout=90):
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=timeout)
    try:
        h = hdrs(auth) if body is not None else (
            {'Authorization': 'Bearer ' + KEY} if (KEY and auth) else {})
        c.request(method, path, body=json.dumps(body) if body is not None else None, headers=h)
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

print('=== 1. models endpoint exposes ONLY mapped public names ===')
st, b = req('GET', '/v1/models')
check('status 200', st == 200, f'got {st}')
ids = [m['id'] for m in json.loads(b).get('data', [])] if st == 200 else []
check('contains mapped name my-qwen', 'my-qwen' in ids, str(ids))
check('does NOT leak upstream qwen3.8-27b', 'qwen3.8-27b' not in ids, str(ids))

print()
print('=== 2. non-streaming chat routes + returns body ===')
st, b = req('POST', '/v1/chat/completions',
            {'model': 'my-qwen', 'messages': [{'role': 'user', 'content': 'hi'}], 'max_tokens': 8})
check('status 200', st == 200, f'got {st}')
try:
    j = json.loads(b)
    check('has choices', 'choices' in j)
    check('upstream model echoed', j.get('model') == 'qwen3.8-27b', j.get('model'))
except Exception as e:
    check('valid json body', False, f'{e} {b[:120]}')

print()
print('=== 3. streaming is truly incremental ===')
c = sqlite3.connect(P, timeout=10)
c.execute('DELETE FROM requests'); c.commit(); c.close()
s = socket.create_connection(('127.0.0.1', PORT), timeout=90)
body = json.dumps({'model': 'my-qwen',
                   'messages': [{'role': 'user', 'content': 'Write a sentence about rivers.'}],
                   'max_tokens': 100, 'stream': True})
auth = f'Authorization: Bearer {KEY}\r\n' if KEY else ''
s.sendall((f'POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n{auth}'
           f'Content-Type: application/json\r\nContent-Length: {len(body)}\r\n\r\n' + body).encode())
s.settimeout(90)
t0 = time.time(); arrivals = []; raw = b''; hdr = False
while True:
    try: d = s.recv(65536)
    except Exception as e: print('   recv err', e); break
    if not d: break
    t = time.time() - t0
    if not hdr:
        raw += d
        if b'\r\n\r\n' in raw: hdr = True; arrivals.append(t)
        continue
    arrivals.append(t); raw += d
    if b'[DONE]' in d: break
s.close()
check('got SSE headers', hdr)
check('multiple incremental deliveries', len(arrivals) > 4, f'{len(arrivals)} deliveries')
spread = (arrivals[-1] - arrivals[0]) if len(arrivals) > 1 else 0
check('delivered over time (true streaming)', spread > 0.15, f'spread={spread:.2f}s')
check('[DONE] sent', b'[DONE]' in raw)

print()
print('=== 4. token usage logged for stream ===')
time.sleep(0.6)
c = conn()
rows = list(c.execute('SELECT status,prompt_tokens,completion_tokens,stream,node_name FROM requests ORDER BY ts DESC LIMIT 1'))
c.close()
check('log row written', len(rows) == 1)
if rows:
    st_, pt, ct, sm, nn = rows[0]
    check('status 200', st_ == 200, str(st_))
    check('stream flag set', sm == 1)
    check('tokens recorded', pt > 0 and ct > 0, f'prompt={pt} completion={ct}')
    check('node name recorded', bool(nn), nn)

print()
print('=== 5. unknown model still routes by priority ===')
st, b = req('POST', '/v1/chat/completions',
            {'model': 'qwen3.8-27b', 'messages': [{'role': 'user', 'content': 'hi'}], 'max_tokens': 4})
check('status 200 (raw upstream name routed)', st == 200, f'got {st}')

print()
print('RESULT:', 'ALL PASS' if ok else 'SOME FAILURES')
sys.exit(0 if ok else 1)
