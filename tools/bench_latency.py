import http.client, json, time, sqlite3, os, sys

# Measure where time goes. Compare:
#   A) upstream DIRECT
#   B) through the gateway (non-stream)
# If B >> A, the gateway adds latency; we then break it down.
UP = ('api.deepseek.com', 443, '/anthropic/v1/messages', 'https')
GW = ('127.0.0.1', 18100, '/v1/chat/completions', 'http')

key = None
p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(p, timeout=10)
row = c.execute("SELECT api_key FROM nodes WHERE name='deepseek-anthropic'").fetchone()
if row: key = row[0]
c.close()

def call(host, port, path, scheme, body, headers, timeout=120):
    t0 = time.time()
    cls = http.client.HTTPSConnection if scheme == 'https' else http.client.HTTPConnection
    c = cls(host, port, timeout=timeout)
    try:
        c.request('POST', path, body=json.dumps(body), headers=headers)
        r = c.getresponse()
        t_first = time.time() - t0
        data = r.read()
        return r.status, t_first, time.time() - t0, len(data)
    finally:
        c.close()

prompt = 'Write a 200 word description of a mountain.'
N = 3

print('=== A) upstream DIRECT (deepseek anthropic) ===')
for i in range(N):
    st, tf, tt, n = call(*UP[:2], UP[2], UP[3],
        {'model': 'deepseek-chat', 'max_tokens': 400,
         'messages': [{'role': 'user', 'content': prompt}]},
        {'Content-Type': 'application/json', 'x-api-key': key, 'anthropic-version': '2023-06-01'})
    print(f'   #{i+1} status={st} first={tf:.2f}s total={tt:.2f}s bytes={n}')

print()
print(f'=== B) through GATEWAY (non-stream) ===')
for i in range(N):
    st, tf, tt, n = call(*GW[:2], GW[2], GW[3],
        {'model': 'deepseek-chat-anthropic', 'max_tokens': 400,
         'messages': [{'role': 'user', 'content': prompt}]},
        {'Content-Type': 'application/json'})
    print(f'   #{i+1} status={st} first={tf:.2f}s total={tt:.2f}s bytes={n}')
