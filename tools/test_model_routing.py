"""Model-name matching regression (thirteenth round + follow-up).

A model_map entry binds a public alias to ONE node + ONE upstream model.
A request whose `model` equals an alias is ANCHORED to that node:
- it lands there even if another enabled node has better priority;
- it must NOT drift to another node when the bound node cannot serve
  (disabled / missing / dead upstream) -> the request fails instead;
- unknown names (placeholders) still route by priority with failover.

Starts tools/mock_upstream.py (:18199) itself. Inserts temporary nodes +
bindings, clicks the GUI "重新加载" button via UIA so the running gateway
picks them up, and removes them afterwards (also on failure).
Usage: python test_model_routing.py [port]
"""
import http.client, json, os, sqlite3, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18201
ROUND = str(int(time.time() * 1000))[-8:]
ALIAS = 'routing-alias-' + ROUND
TMP = 'routing-tmp-' + ROUND
UPSTREAM = 'routing-upstream-' + ROUND
DEAD_ALIAS = 'routing-dead-alias-' + ROUND
DEAD_TMP = 'routing-dead-tmp-' + ROUND
DEAD_UP = 'routing-dead-up-' + ROUND

ok = True
def check(name, cond, detail=''):
    global ok
    if not cond: ok = False
    print(f'  [{"PASS" if cond else "FAIL"}] {name}' + (f'  {detail}' if detail else ''))

def ask(model, timeout=90):
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=timeout)
    try:
        c.request('POST', '/v1/chat/completions',
                  body=json.dumps({'model': model, 'messages': [{'role': 'user', 'content': 'hi'}],
                                   'max_tokens': 8}),
                  headers={'Content-Type': 'application/json'})
        r = c.getresponse()
        return r.status, r.read().decode('utf-8', 'replace')[:200]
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
    c.execute("DELETE FROM nodes WHERE name IN (?,?)", (TMP, DEAD_TMP))
    c.execute("DELETE FROM model_map WHERE public_name IN (?,?)", (ALIAS, DEAD_ALIAS))
    c.commit(); c.close()

def reload_gui(until):
    """Click 重新加载 so reloadNodes() picks up DB changes. UIA's InvokePattern
    returns before Qt runs the button's slot on the GUI thread, so poll the
    gateway until `until()` says the change is live."""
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
    # /v1/models reads the DB directly, so polling it does not prove the
    # in-memory node list was reloaded. Wait a moment for the Qt slot first.
    time.sleep(0.8)
    for _ in range(20):
        time.sleep(0.25)
        try:
            if until():
                return True
        except Exception:
            pass
    return False

def models_ids():
    conn = http.client.HTTPConnection('127.0.0.1', PORT, timeout=5)
    conn.request('GET', '/v1/models')
    r = conn.getresponse()
    ids = [m['id'] for m in json.loads(r.read().decode()).get('data', [])]
    conn.close()
    return ids

mock = subprocess.Popen([sys.executable, os.path.join(HERE, 'mock_upstream.py')],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
saved_enabled = {}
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
    # Enabled node pointing at a dead port, bound to DEAD_ALIAS.
    c.execute("INSERT INTO nodes (name,base_url,api_key,extra_headers,priority,enabled,protocol) "
              "VALUES (?,'http://127.0.0.1:59999/v1','','{}',999,1,'openai')", (DEAD_TMP,))
    dead_id = c.execute('SELECT last_insert_rowid()').fetchone()[0]
    c.execute("INSERT INTO model_map (public_name,node_id,upstream_model) VALUES (?,?,?)",
              (DEAD_ALIAS, dead_id, DEAD_UP))
    c.commit(); c.close()
    if not reload_gui(lambda: ALIAS in models_ids() and DEAD_ALIAS in models_ids()):
        print('### reload did not pick up the temporary nodes; is the gateway service running?')
        raise SystemExit(2)

    print('=== 1. alias bound to worst-priority node routes there ===')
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
    print('=== 2. unknown placeholder still routes by priority ===')
    unknown = 'totally-unknown-' + ROUND
    base = max_req_id()
    st, b = ask(unknown)
    rows = rows_after(base, unknown)
    print('   ', st, b)
    print('    log:', rows)
    check('200', st == 200, f'got {st}')
    row = rows[-1] if rows else None
    check('landed on a different (higher-priority) node', row is not None and row[0] != TMP, str(row))

    print()
    print('=== 3. bound node disabled: request fails, no drift to other nodes ===')
    c = sqlite3.connect(P, timeout=10)
    c.execute("UPDATE nodes SET enabled=0 WHERE name=?", (TMP,))
    c.commit(); c.close()
    if not reload_gui(lambda: ALIAS not in models_ids()):
        print('### reload did not reflect disabled node')
        raise SystemExit(2)
    base = max_req_id()
    st, b = ask(ALIAS)
    rows = rows_after(base, ALIAS)
    print('   ', st, b)
    print('    log:', rows)
    check('request rejected (503)', st == 503, f'got {st}')
    check('error mentions the bound node is disabled', 'disabled' in b.lower(), b)
    check('no other node received the request',
          all((r[0] or '') == '' for r in rows), str(rows))
    check('no successful call on any node', all(r[3] != 200 for r in rows), str(rows))

    print()
    print('=== 4. bound node unresponsive: fails, no drift to other nodes ===')
    base = max_req_id()
    st, b = ask(DEAD_ALIAS)
    rows = rows_after(base, DEAD_ALIAS)
    print('   ', st, b)
    print('    log:', rows)
    check('request fails (5xx)', st is not None and st >= 500, f'got {st}')
    check('no other node received the request', all((r[0] or '') == '' for r in rows), str(rows))
    check('no successful call on any node', all(r[3] != 200 for r in rows), str(rows))

    # Cleanup stats: (no explicit re-enable needed; cleanup deletes them)
finally:
    cleanup()
    mock.terminate()

print()
print('RESULT:', 'ALL PASS' if ok else 'SOME FAILURES')
sys.exit(0 if ok else 1)
