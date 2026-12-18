import socket, json, time

# Verify TRUE streaming: chunks must arrive spread over time, not all at once.
# A buffered implementation would deliver everything at the end.
def timed_stream(prompt='Write a short paragraph about the ocean.', maxtok=120):
    s = socket.create_connection(('127.0.0.1', 8787), timeout=60)
    body = json.dumps({'model': 'my-qwen',
                       'messages': [{'role': 'user', 'content': prompt}],
                       'max_tokens': maxtok, 'stream': True})
    s.sendall((
        'POST /v1/chat/completions HTTP/1.1\r\n'
        'Host: 127.0.0.1:8787\r\n'
        'Content-Type: application/json\r\n'
        f'Content-Length: {len(body)}\r\n'
        '\r\n' + body
    ).encode())
    s.settimeout(60)
    t0 = time.time()
    arrivals = []
    buf = b''
    header_done = False
    try:
        while True:
            b = s.recv(65536)
            if not b:
                break
            t = time.time() - t0
            if not header_done:
                buf += b
                if b'\r\n\r\n' in buf:
                    header_done = True
                    arrivals.append((t, 'HEADERS'))
                continue
            arrivals.append((t, len(b)))
            if b'[DONE]' in b:
                break
    except Exception as e:
        print('recv:', type(e).__name__, e)
    finally:
        s.close()

    print(f'elapsed: {time.time()-t0:.2f}s  deliveries: {len(arrivals)}')
    for t, n in arrivals[:12]:
        print(f'   t={t:6.2f}s  {n}')
    if len(arrivals) > 12:
        print(f'   ... {len(arrivals)-12} more ...')
        for t, n in arrivals[-4:]:
            print(f'   t={t:6.2f}s  {n}')
    spread = arrivals[-1][0] - arrivals[1][0] if len(arrivals) > 2 else 0
    print(f'incremental spread (first body -> last body): {spread:.2f}s')
    print('VERDICT:', 'TRUE STREAMING' if spread > 0.15 and len(arrivals) > 4 else 'BUFFERED/SUSPECT')

timed_stream()
