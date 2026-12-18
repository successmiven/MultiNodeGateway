import sqlite3, os, sys

p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(p, timeout=10)

cmd = sys.argv[1] if len(sys.argv) > 1 else 'show'

if cmd == 'seed':
    c.execute("DELETE FROM nodes")
    c.execute("DELETE FROM model_map")
    c.execute(
        "INSERT INTO nodes (name, base_url, api_key, extra_headers, priority, enabled) "
        "VALUES (?,?,?,?,?,?)",
        ('local-upstream', 'http://127.0.0.1:18200/v1', '', '{}', 10, 1))
    nid = c.execute("SELECT last_insert_rowid()").fetchone()[0]
    c.execute(
        "INSERT INTO model_map (public_name, node_id, upstream_model) VALUES (?,?,?)",
        ('my-qwen', nid, 'qwen3.8-27b'))
    c.execute("INSERT INTO settings (k,v) VALUES ('port','8787') "
              "ON CONFLICT(k) DO UPDATE SET v=excluded.v")
    c.execute("INSERT INTO settings (k,v) VALUES ('retriesPerNode','1') "
              "ON CONFLICT(k) DO UPDATE SET v=excluded.v")
    c.commit()
    print('seeded node id', nid)
elif cmd == 'clearreq':
    c.execute("DELETE FROM requests")
    c.commit()
    print('cleared requests')

for row in c.execute("SELECT id,name,base_url,priority,enabled FROM nodes"):
    print('node:', row)
for row in c.execute("SELECT id,public_name,node_id,upstream_model FROM model_map"):
    print('map :', row)
for row in c.execute("SELECT k,v FROM settings"):
    print('set :', row)
c.close()
