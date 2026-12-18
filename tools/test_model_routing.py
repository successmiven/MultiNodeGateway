"""Model-name matching regression (thirteenth round).

A model_map entry binds a public alias to ONE node + ONE upstream model.
A request whose `model` equals an alias must land on that node first even if
another enabled node has better priority; unknown names (placeholders) still
fall back to plain priority routing.

Starts tools/mock_upstream.py (:18199) itself. Inserts temporary node +
binding, clicks the GUI "重新加载" button via UIA so the running gateway
picks them up, and removes them afterwards (also on failure). Deletes the
request log rows. Usage: python test_model_routing.py [port]
"""
import http.client, json, os, sqlite3, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18201
ROUND = str(int(time.time() * 1000))[-8:]
ALIAS = 'routing-alias-' + ROUND
TMP = 'routing-tmp-' + ROUND
UPSTREAM = 'routing-upstream-' + ROUND

ok = True
def check(name, cond, detail=''):
    global ok
    if not cond: ok = False
    print(f'  [{"PASS" if cond else "FAIL"}] {name}' + (f'  {detail}' if detail else ''))

def ask(model):
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=60)
    try:
        c.request('POST', '/v1/chat/completions',
                  body=json.dumps({'model': model, 'messages': [{'role': 'user', 'content': 'hi'}],
                                   'max_tokens': 8}),
                  headers={'Content-Type': 'application/json'})
        r = c.getresponse()
        return r.status, r.read().decode('utf-8', 'replace')[:80]
    except Exception as e:
        return None, f'{type(e).__name__}: {e}'
    finally:
        c.close()

def max_req_id():
    c = sqlite3.connect(P, timeout=10)
    try:
        return c.execute('SELECT COALESCE(MAX(id),0) FROM requests').fetchone()[0]
    finally:
        c.close()

def rows_after(base_id, model_filter):
    """Rows for our request only: another client may hit the gateway at the
    same moment, so never look at the newest row globally."""
    time.sleep(0.4)
    c = sqlite3.connect(P, timeout=10)
    try:
        return list(c.execute(
            'SELECT node_name, model, upstream_model, status FROM requests '
            'WHERE id > ? AND model = ? ORDER BY id', (base_id, model_filter)))
    finally:
        c.close()

def cleanup():
    c = sqlite3.connect(P, timeout=10)
    c.execute("DELETE FROM nodes WHERE name=?", (TMP,))
    c.execute("DELETE FROM model_map WHERE public_name=?", (ALIAS,))
    c.commit(); c.close()

def reload_gui(alias):
    """Click 重新加载 so reloadNodes() picks up the temporary node. UIA's
    InvokePattern returns before Qt runs the button's slot on the GUI thread,
    so wait until /v1/models actually reflects the new binding."""
    old = os.environ.get('PYTHONIOENCODING')
    os.environ['PYTHONIOENCODING'] = 'utf-8'
    try:
        subprocess.run(['powershell', '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
                        os.path.join(HERE, 'uia_click.ps1'), '-ButtonText', '重新加载'],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
    except Exception:
        pass
    finally:
        if old is None: os.environ.pop('PYTHONIOENCODING', None)
        else: os.environ['PYTHONIOENCODING'] = old
    for _ in range(20):
        time.sleep(0.25)
        try:
            conn = http.client.HTTPConnection('127.0.0.1', PORT, timeout=5)
            conn.request('GET', '/v1/models')
            r = conn.getresponse()
            ids = [m['id'] for m in json.loads(r.read().decode()).get('data', [])]
            conn.close()
            if alias in ids:
                return True
        except Exception:
            pass
    return False

mock = subprocess.Popen([sys.executable, os.path.join(HERE, 'mock_upstream.py')],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    time.sleep(1.5)
    cleanup()
    c = sqlite3.connect(P, timeout=10)
    # Enabled mock node with the WORST priority: its alias must still win.
    c.execute("INSERT INTO nodes (name,base_url,api_key,extra_headers,priority,enabled,protocol) "
              "VALUES (?,'http://127.0.0.1:18199/v1','','{}',999,1,'openai')", (TMP,))
    tmp_id = c.execute('SELECT last_insert_rowid()').fetchone()[0]
    c.execute("INSERT INTO model_map (public_name,node_id,upstream_model) VALUES (?,?,?)",
              (ALIAS, tmp_id, UPSTREAM))
    c.execute("DELETE FROM requests")
    c.commit(); c.close()
    if not reload_gui(ALIAS):
        print('### reload did not pick up the temporary node; is the gateway service running?')
        raise SystemExit(2)

    print('=== alias bound to worst-priority node routes there ===')
    base = max_req_id()
    st, b = ask(ALIAS)
    rows = rows_after(base, ALIAS)
    print('   ', st, b)
    print('    log:', rows)
    check('200', st == 200, f'got {st}')
    check('one log row for our request', len(rows) == 1, str(rows))
    row = rows[-1] if rows else None
    check('landed on bound node', row is not None and row[0] == TMP, str(row))
    check('upstream model is the alias binding', row is not None and row[2] == UPSTREAM, str(row))

    print()
    print('=== unknown placeholder still routes by priority ===')
    unknown = 'totally-unknown-' + ROUND
    base = max_req_id()
    st, b = ask(unknown)
    rows = rows_after(base, unknown)
    print('   ', st, b)
    print('    log:', rows)
    check('200', st == 200, f'got {st}')
    row = rows[-1] if rows else None
    check('landed on a different (higher-priority) node', row is not None and row[0] != TMP, str(row))
finally:
    cleanup()
    mock.terminate()

print()
print('RESULT:', 'ALL PASS' if ok else 'SOME FAILURES')
sys.exit(0 if ok else 1)
