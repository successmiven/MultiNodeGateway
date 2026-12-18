import socket, json, sqlite3, os, time, sys

# The worst case in the original bug: the client gives up / disconnects
# mid-stream. Previously the releaser never ran, so the request vanished from
# the log entirely (and no tokens were counted). It must now leave a row.
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = 18100

c = sqlite3.connect(P, timeout=10); c.execute('DELETE FROM requests'); c.commit(); c.close()

s = socket.create_connection(('127.0.0.1', PORT), timeout=120)
body = json.dumps({'model': 'deepseek-chat-anthropic',
                   'messages': [{'role': 'user', 'content':
                       'Write a very long 800-word essay about the ocean.'}],
                   'max_tokens': 1500, 'stream': True})
s.sendall(('POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n'
           'Content-Type: application/json\r\n'
           f'Content-Length: {len(body)}\r\n\r\n' + body).encode())
s.settimeout(120)

# Read a little, then hang up abruptly (RST) like a cancelled client.
got = 0
t0 = time.time()
while time.time() - t0 < 12:
    d = s.recv(65536)
    if not d:
        break
    got += len(d)
    if got > 4000:
        break

# Force an abort rather than a clean close.
import struct
s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
s.close()
print(f'aborted after {got} bytes at t={time.time()-t0:.1f}s')

# Poll for a row; it must exist even though the stream never completed.
found = None
for i in range(30):
    time.sleep(1.0)
    c = sqlite3.connect(P, timeout=10)
    rows = list(c.execute("SELECT id,status,stream,finished,prompt_tokens,completion_tokens,"
                          "length(resp_body) FROM requests"))
    c.close()
    if rows:
        found = rows[0]
        print(f'  [t={i+1}s] row: id={found[0]} status={found[1]} stream={found[2]} '
              f'finished={found[3]} tokens={found[4]}/{found[5]} resplen={found[6]}')
        break

ok = found is not None
print()
print('RESULT:', 'PASS' if ok else 'FAIL',
      '(aborted stream left a log row)' if ok else '(no row at all - bug still present)')
sys.exit(0 if ok else 1)
