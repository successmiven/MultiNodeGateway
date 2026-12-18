import http.client, json, os, sqlite3, sys, time

P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8787

def req(model, stream=False, timeout=90):
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=timeout)
    body = json.dumps({'model': model,
                       'messages': [{'role': 'user', 'content': 'hi'}],
                       'max_tokens': 4, 'stream': stream})
    try:
        c.request('POST', '/v1/chat/completions', body=body,
                  headers={'Content-Type': 'application/json'})
        r = c.getresponse()
        data = r.read().decode('utf-8', 'replace')
        return r.status, data
    except Exception as e:
        return None, f'{type(e).__name__}: {e}'
    finally:
        c.close()

c = sqlite3.connect(P, timeout=10)
c.execute('DELETE FROM requests'); c.commit(); c.close()

print('=== model field is now a placeholder: any value must route ===')
models = ['my-qwen', 'gpt-4o', 'claude-3', 'default', 'whatever-xyz',
          '', 'qwen3.8-27b', 'some/very/odd:name@v2']
ok = True
for m in models:
    st, data = req(m)
    good = (st == 200)
    if not good: ok = False
    print(f'  [{"PASS" if good else "FAIL"}] model={m!r:28} -> HTTP {st}')

print()
print('=== the log records both the client value and the real upstream model ===')
time.sleep(0.8)
c = sqlite3.connect(P, timeout=10)
rows = list(c.execute(
    "SELECT model, upstream_model, node_name, status, prompt_tokens, completion_tokens, "
    "length(req_body), length(resp_body) FROM requests ORDER BY ts"))
for r in rows:
    print('   client=%-14r upstream=%-12r node=%-14s st=%s tok=%s/%s reqlen=%s resplen=%s' % r)
if rows:
    ok = ok and all(r[1] == 'qwen3.8-27b' for r in rows)
    ok = ok and all(r[6] > 0 for r in rows)
c.close()
print()
print('RESULT:', 'ALL PASS' if ok else 'SOME FAILURES')
sys.exit(0 if ok else 1)
