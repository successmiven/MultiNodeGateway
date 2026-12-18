import http.client, json, time, sqlite3, os, socket, sys

# Streaming comparison. This is what actually matters to the user.
key = None
p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(p, timeout=10)
row = c.execute("SELECT api_key FROM nodes WHERE name='deepseek-anthropic'").fetchone()
if row: key = row[0]
c.close()

prompt = 'Write a 200 word description of a mountain.'

def stream_upstream(model):
    c = http.client.HTTPSConnection('api.deepseek.com', 443, timeout=120)
    c.request('POST', '/anthropic/v1/messages', body=json.dumps({
        'model': model, 'max_tokens': 400, 'stream': True,
        'messages': [{'role': 'user', 'content': prompt}]}),
        headers={'Content-Type': 'application/json', 'x-api-key': key,
                 'anthropic-version': '2023-06-01'})
    r = c.getresponse()
    t0 = time.time(); first = None; deltas = 0; total = 0
    for line in r:
        if first is None: first = time.time() - t0
        deltas += 1; total += len(line)
        if b'message_stop' in line: break
    c.close()
    return r.status, first, time.time() - t0, deltas, total

def stream_gateway(model):
    s = socket.create_connection(('127.0.0.1', 18100), timeout=120)
    body = json.dumps({'model': model, 'max_tokens': 400, 'stream': True,
                       'messages': [{'role': 'user', 'content': prompt}]})
    s.sendall(('POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n'
               'Content-Type: application/json\r\n'
               f'Content-Length: {len(body)}\r\n\r\n' + body).encode())
    s.settimeout(120)
    t0 = time.time(); first = None; deltas = 0; total = 0
    buf = b''
    while True:
        d = s.recv(65536)
        if not d: break
        if first is None: first = time.time() - t0
        deltas += 1; total += len(d); buf += d
        if b'message_stop' in buf or b'[DONE]' in buf: break
    s.close()
    return (200 if b'200' in buf[:20] else 0), first, time.time() - t0, deltas, total

print('=== STREAMING: upstream direct (anthropic) ===')
for i in range(3):
    st, f, t, n, b = stream_upstream('deepseek-chat')
    print(f'   #{i+1} status={st} first={f:.2f}s total={t:.2f}s chunks={n} bytes={b}')

print()
print('=== STREAMING: through gateway ===')
for i in range(3):
    st, f, t, n, b = stream_gateway('deepseek-chat-anthropic')
    print(f'   #{i+1} status={st} first={f:.2f}s total={t:.2f}s recvs={n} bytes={b}')
