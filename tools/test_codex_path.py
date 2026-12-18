import http.client, json, sqlite3, os, socket, time, sys

# Codex-style verification against the mock upstream:
#  - /v1/responses streaming logs a row DURING the stream
#  - usage from a large response.completed event is recorded
#  - node totals include it
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = 8787

c = sqlite3.connect(P, timeout=10); c.execute('DELETE FROM requests'); c.commit(); c.close()

ok = True
def check(name, cond, detail=''):
    global ok
    if not cond: ok = False
    print(f'  [{"PASS" if cond else "FAIL"}] {name}' + (f'  {detail}' if detail else ''))

print('=== responses (Codex style) with large response.completed usage event ===')
s = socket.create_connection(('127.0.0.1', PORT), timeout=60)
body = json.dumps({'model': 'gpt-5-codex', 'input': 'hello from codex',
                   'max_output_tokens': 500, 'stream': True})
s.sendall(('POST /v1/responses HTTP/1.1\r\nHost: x\r\n'
           'Content-Type: application/json\r\n'
           f'Content-Length: {len(body)}\r\n\r\n' + body).encode())
s.settimeout(60)

raw = b''
saw_row_mid = False
t0 = time.time()
try:
    while time.time() - t0 < 40:
        d = s.recv(65536)
        if not d:
            break
        raw += d
        # Poll for the row while streaming.
        if not saw_row_mid:
            c = sqlite3.connect(P, timeout=10)
            rows = list(c.execute('SELECT finished FROM requests'))
            c.close()
            if rows and rows[0][0] == 0:
                saw_row_mid = True
                print(f'  (row visible mid-stream at t={time.time()-t0:.1f}s)')
        if b'response.completed' in raw:
            break
except Exception as e:
    print('  recv:', type(e).__name__, e)
s.close()

check('SSE headers received', b'text/event-stream' in raw)
check('row appeared during stream', saw_row_mid)
check('large terminal event relayed', b'response.completed' in raw,
      f'{len(raw)} bytes')

time.sleep(1.2)
c = sqlite3.connect(P, timeout=10)
rows = list(c.execute("SELECT id,model,upstream_model,status,stream,finished,"
                      "prompt_tokens,completion_tokens,length(resp_body) FROM requests"))
totals = list(c.execute("SELECT node_id,SUM(prompt_tokens),SUM(completion_tokens),COUNT(*) "
                        "FROM requests WHERE node_id>0 GROUP BY node_id"))
c.close()
for r in rows:
    print(f'  row: id={r[0]} client={r[1]!r} upstream={r[2]!r} status={r[3]} '
          f'stream={r[4]} finished={r[5]} tokens={r[6]}/{r[7]} resplen={r[8]}')
for t in totals:
    print(f'  node totals: node={t[0]} prompt={t[1]} completion={t[2]} requests={t[3]}')

check('row finalised', bool(rows) and rows[0][5] == 1)
check('usage from response.completed recorded (77/321)',
      bool(rows) and rows[0][6] == 77 and rows[0][7] == 321,
      f'got {rows[0][6]}/{rows[0][7]}' if rows else 'no row')
check('node totals include it', bool(totals) and totals[0][1] == 77 and totals[0][2] == 321,
      str(totals))
check('upstream model rewritten', bool(rows) and rows[0][2] == 'mock-model',
      rows[0][2] if rows else '')

print()
print('RESULT:', 'ALL PASS' if ok else 'SOME FAILURES')
sys.exit(0 if ok else 1)
