import sqlite3, os, http.client, json, time

p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')

def db():
    return sqlite3.connect(p, timeout=10)

def post_gw(body, port=8787, timeout=90):
    c = http.client.HTTPConnection('127.0.0.1', port, timeout=timeout)
    try:
        c.request('POST', '/v1/chat/completions', body=json.dumps(body),
                  headers={'Content-Type': 'application/json'})
        r = c.getresponse()
        return r.status, r.read().decode('utf-8', 'replace')[:250]
    except Exception as e:
        return None, f'{type(e).__name__}: {e}'
    finally:
        c.close()

print('=== FAILOVER TEST ===')
c = db()
c.execute("DELETE FROM requests")
# Node 5 = dead endpoint (higher priority number = tried later, so put dead FIRST
# with priority 1 to prove failover moves to the healthy node).
c.execute("DELETE FROM nodes WHERE id=5")
c.execute("INSERT INTO nodes (id,name,base_url,api_key,extra_headers,priority,enabled) "
          "VALUES (5,'dead-node','http://127.0.0.1:59999/v1','','{}',1,1)")
# Healthy node gets a worse priority so it is the fallback.
c.execute("UPDATE nodes SET priority=50 WHERE id=1")
c.commit()
print('  nodes now:')
for row in c.execute("SELECT id,name,base_url,priority,enabled FROM nodes ORDER BY priority"):
    print('   ', row)
c.close()

t0 = time.time()
st, body = post_gw({'model': 'qwen3.8-27b', 'messages': [{'role': 'user', 'content': 'hi'}],
                    'max_tokens': 8})
print(f'  result: status={st} in {time.time()-t0:.1f}s')
print('  body:', body[:200])

print()
print('=== request log ===')
c = db()
for row in c.execute("SELECT ts,node_id,node_name,model,status,stream,substr(error,1,60) "
                     "FROM requests ORDER BY ts"):
    print('   ', row)
print()
print('=== node cooldown state (failUntil via consecutive fails) ===')
c.close()
