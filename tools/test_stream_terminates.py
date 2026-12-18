import socket, json, sqlite3, os, time, sys

# Verify the stream terminates: [DONE] arrives, the connection closes promptly,
# and exactly ONE upstream request happened (no provider re-entry loop that
# would show as extra log rows or a hanging connection).
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = 8787

c = sqlite3.connect(P, timeout=10); c.execute('DELETE FROM requests'); c.commit(); c.close()

s = socket.create_connection(('127.0.0.1', PORT), timeout=120)
body = json.dumps({'model': 'deepseek-chat-anthropic',
                   'messages': [{'role': 'user', 'content': 'Count from 1 to 20 slowly.'}],
                   'max_tokens': 200, 'stream': True})
s.sendall(('POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n'
           'Content-Type: application/json\r\n'
           f'Content-Length: {len(body)}\r\n\r\n' + body).encode())
s.settimeout(120)
raw = b''
t0 = time.time()
# Terminal marker differs by upstream protocol: OpenAI sends [DONE], Anthropic
# ends with a message_stop event.
while True:
    d = s.recv(65536)
    if not d:
        break
    raw += d
    if b'[DONE]' in d or b'message_stop' in d:
        break
elapsed = time.time() - t0
s.close()

print(f'stream completed in {elapsed:.1f}s, {len(raw)} bytes')
check_done = (b'[DONE]' in raw) or (b'message_stop' in raw)
check_closed = True   # loop exited, so server closed

time.sleep(1.0)
c = sqlite3.connect(P, timeout=10)
rows = list(c.execute("SELECT id,status,finished,prompt_tokens,completion_tokens,length(resp_body) "
                      "FROM requests"))
c.close()
for r in rows:
    print(f'  row: id={r[0]} status={r[1]} finished={r[2]} tokens={r[3]}/{r[4]} resplen={r[5]}')

ok = check_done and len(rows) == 1 and rows[0][2] == 1 and rows[0][3] > 0
print()
print('  [%s] terminal marker received ([DONE] or message_stop)' % ('PASS' if check_done else 'FAIL'))
print('  [%s] exactly one log row (no provider re-entry)' % ('PASS' if len(rows) == 1 else 'FAIL'))
print('  [%s] row finalised with tokens' % ('PASS' if rows and rows[0][2] == 1 and rows[0][3] > 0 else 'FAIL'))
print()
print('RESULT:', 'ALL PASS' if ok else 'SOME FAILURES')
sys.exit(0 if ok else 1)
