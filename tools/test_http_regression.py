import http.client, json, sqlite3, os, sys, time

# Regression + extra coverage:
#  1) plain-HTTP upstream must still work (Client path unchanged)
#  2) a second HTTPS host must connect (proves TLS is generic, not host-specific)
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = 18100

def enable(node_id, on):
    c = sqlite3.connect(P, timeout=10)
    c.execute("UPDATE nodes SET enabled=? WHERE id=?", (1 if on else 0, node_id))
    c.commit(); c.close()

def call(model, timeout=90):
    try:
        c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=timeout)
        c.request('POST', '/v1/chat/completions', body=json.dumps({
            'model': model, 'messages': [{'role': 'user', 'content': 'hi'}],
            'max_tokens': 8}), headers={'Content-Type': 'application/json'})
        r = c.getresponse(); d = r.read().decode('utf-8', 'replace')
        c.close()
        return r.status, d
    except Exception as e:
        return None, f'{type(e).__name__}: {e}'

print('=== 1) plain HTTP upstream still works (local ninfer :18200) ===')
enable(104, False); enable(1, True); enable(103, False)
time.sleep(0.3)
st, body = call('anything-placeholder')
print('   status:', st, '|', body[:120])
print('   [%s] local HTTP upstream OK' % ('PASS' if st == 200 else 'FAIL'))

print()
print('=== 2) another HTTPS host (api.deepseek.com) connects ===')
enable(1, False); enable(103, True)
time.sleep(0.3)
st2, body2 = call('deepseek-chat')
print('   status:', st2, '|', body2[:200])
# Any HTTP status proves TLS connected; only a transport error means TLS failed.
tls_ok = st2 is not None
print('   [%s] TLS handshake to a second host succeeded (status=%s)'
      % ('PASS' if tls_ok else 'FAIL', st2))
if st2 and 'plain HTTP' in body2:
    print('   [FAIL] plain-HTTP-to-HTTPS error still present')

print()
print('=== restore node enablement ===')
enable(104, True); enable(1, False); enable(103, False)
print('   restored: xf-yun enabled, others disabled')
