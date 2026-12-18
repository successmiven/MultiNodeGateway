import sqlite3, os, http.client, json, time

p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')

def post_gw(body, timeout=90):
    c = http.client.HTTPConnection('127.0.0.1', 8787, timeout=timeout)
    try:
        c.request('POST', '/v1/chat/completions', body=json.dumps(body),
                  headers={'Content-Type': 'application/json'})
        r = c.getresponse()
        return r.status, r.read().decode('utf-8', 'replace')[:120]
    except Exception as e:
        return None, f'{type(e).__name__}: {e}'
    finally:
        c.close()

body = {'model': 'qwen3.8-27b', 'messages': [{'role': 'user', 'content': 'hi'}], 'max_tokens': 4}

# After the first failure the dead node should be in cooldown (retriesPerNode=1
# means it needs 2 failed attempts to trip). Run a few requests and watch the
# latency drop once cooldown engages.
for i in range(4):
    t0 = time.time()
    st, b = post_gw(body)
    print(f'  req {i+1}: status={st} {time.time()-t0:.2f}s')

c = sqlite3.connect(p)
print()
print('requests logged:')
for row in c.execute("SELECT node_name,status FROM requests ORDER BY ts DESC LIMIT 6"):
    print('   ', row)
c.close()
