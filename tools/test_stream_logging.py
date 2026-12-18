import http.client, json, os, sqlite3, socket, time

P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = 8787

c = sqlite3.connect(P, timeout=10)
c.execute('DELETE FROM requests'); c.commit(); c.close()

# One streaming request with a placeholder model.
s = socket.create_connection(('127.0.0.1', PORT), timeout=90)
body = json.dumps({'model': 'placeholder-model',
                   'messages': [{'role': 'user', 'content': 'Count 1 to 5'}],
                   'max_tokens': 40, 'stream': True})
s.sendall(('POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n'
           'Content-Type: application/json\r\n'
           f'Content-Length: {len(body)}\r\n\r\n' + body).encode())
s.settimeout(90)
got = b''
while True:
    d = s.recv(65536)
    if not d: break
    got += d
    if b'[DONE]' in d: break
s.close()
print('stream bytes received:', len(got))

time.sleep(1.0)
c = sqlite3.connect(P, timeout=10)
print()
print('=== log row for the stream ===')
for r in c.execute("SELECT model, upstream_model, node_id, node_name, status, stream, "
                   "prompt_tokens, completion_tokens, length(req_body), length(resp_body) "
                   "FROM requests ORDER BY ts DESC LIMIT 1"):
    print('  client model :', r[0])
    print('  upstream     :', r[1])
    print('  node         :', r[3], '(id', str(r[2]) + ')')
    print('  status/stream:', r[4], '/', r[5])
    print('  tokens       :', r[6], '/', r[7])
    print('  req_body len :', r[8])
    print('  resp_body len:', r[9])

print()
print('=== node rollup (what the node table will show) ===')
for r in c.execute("SELECT node_id, SUM(prompt_tokens), SUM(completion_tokens), COUNT(*), MAX(ts) "
                   "FROM requests WHERE node_id > 0 GROUP BY node_id"):
    print('  node %s: prompt=%s completion=%s requests=%s last=%s' % r)
    print('       last formatted:', time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(r[4] / 1000)))
c.close()
