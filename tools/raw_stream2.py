import http.client, json, socket, time

# The probe (first, NullSink) call succeeds, but the second "real body" call
# produces nothing. Check: does the second upstream call itself work, and does
# the gateway write anything at all?
def raw_stream(maxtok=24):
    s = socket.create_connection(('127.0.0.1', 8787), timeout=25)
    body = json.dumps({'model': 'my-qwen',
                       'messages': [{'role': 'user', 'content': 'Say hi'}],
                       'max_tokens': maxtok, 'stream': True})
    s.sendall((
        'POST /v1/chat/completions HTTP/1.1\r\n'
        'Host: 127.0.0.1:8787\r\n'
        'Content-Type: application/json\r\n'
        f'Content-Length: {len(body)}\r\n'
        '\r\n' + body
    ).encode())
    got = b''
    t0 = time.time()
    s.settimeout(25)
    try:
        while time.time() - t0 < 25:
            b = s.recv(65536)
            if not b:
                print('  server closed')
                break
            got += b
            if b'[DONE]' in got:
                break
    except Exception as e:
        print('  recv:', type(e).__name__, e)
    finally:
        s.close()
    print('  elapsed: %.1fs  bytes: %d' % (time.time() - t0, len(got)))
    head, _, rest = got.partition(b'\r\n\r\n')
    print('  headers:', head.decode('utf-8', 'replace')[:300])
    print('  payload len:', len(rest))
    print('  payload head:', rest[:300])

print('=== raw stream (25s budget) ===')
raw_stream()
