import socket, json, sqlite3, os, time, threading, sys

# Verify the fix for "streams only appear in the log after they finish":
# start a long streaming request, then poll the DB WHILE it is still running.
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = 8787

c = sqlite3.connect(P, timeout=10); c.execute('DELETE FROM requests'); c.commit(); c.close()

result = {}

def long_stream():
    s = socket.create_connection(('127.0.0.1', PORT), timeout=180)
    body = json.dumps({'model': 'gpt-4o',
                       'messages': [{'role': 'user', 'content':
                           'Write a detailed 400-word essay about the history of computing.'}],
                       'max_tokens': 1200, 'stream': True})
    s.sendall(('POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n'
               'Content-Type: application/json\r\n'
               f'Content-Length: {len(body)}\r\n\r\n' + body).encode())
    s.settimeout(180)
    total = 0
    try:
        while True:
            d = s.recv(65536)
            if not d:
                break
            total += len(d)
            if b'[DONE]' in d:
                break
    except Exception as e:
        result['err'] = f'{type(e).__name__}: {e}'
    finally:
        s.close()
    result['total'] = total
    result['done'] = time.time()

t = threading.Thread(target=long_stream, daemon=True)
t0 = time.time()
t.start()

# Poll while the stream is in flight.
saw_during = False
mid_row = None
for i in range(40):
    time.sleep(0.5)
    c = sqlite3.connect(P, timeout=10)
    rows = list(c.execute("SELECT ts,status,stream,finished,prompt_tokens,completion_tokens "
                          "FROM requests"))
    c.close()
    if rows and not saw_during and not t.is_alive():
        break
    if rows:
        r = rows[0]
        elapsed = time.time() - t0
        if not r[3]:   # finished == 0 -> still streaming
            saw_during = True
            mid_row = r
            print(f'  [t={elapsed:5.1f}s] row present DURING stream: status={r[1]} '
                  f'stream={r[2]} finished={r[3]} tokens={r[4]}/{r[5]}')
            break
        else:
            print(f'  [t={elapsed:5.1f}s] row only after completion (finished={r[3]})')

t.join(timeout=170)
print()
print(f'stream finished: {result.get("total")} bytes, err={result.get("err")}')

time.sleep(1.0)
c = sqlite3.connect(P, timeout=10)
rows = list(c.execute("SELECT status,stream,finished,prompt_tokens,completion_tokens,"
                      "length(resp_body),error FROM requests"))
c.close()
for r in rows:
    print(f'  final row: status={r[0]} stream={r[1]} finished={r[2]} '
          f'tokens={r[3]}/{r[4]} resplen={r[5]} err={r[6][:60]!r}')

ok = saw_during and rows and rows[0][2] == 1 and rows[0][3] > 0 and rows[0][4] > 0
print()
print('RESULT:', 'PASS' if ok else 'FAIL',
      '(row visible mid-stream + finalised with tokens)' if ok else
      f'(saw_during={saw_during}, final={rows})')
sys.exit(0 if ok else 1)
