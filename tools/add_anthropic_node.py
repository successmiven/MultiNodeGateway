import sqlite3, os, sys

# Register an Anthropic-protocol node (deepseek's Anthropic-compatible endpoint).
# Usage: add_anthropic_node.py [enable|disable]
p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(p, timeout=10)

name = 'deepseek-anthropic'

mode = sys.argv[1] if len(sys.argv) > 1 else 'enable'
if mode in ('enable', 'disable'):
    want = 1 if mode == 'enable' else 0
    n = c.execute("UPDATE nodes SET enabled=? WHERE name=?", (want, name)).rowcount
    c.commit()
    print(f'{mode}: updated {n} row(s)')

if mode == 'disable':
    for r in c.execute("SELECT id,name,COALESCE(protocol,'openai'),priority,enabled FROM nodes ORDER BY priority"):
        print(' node:', r)
    c.close()
    sys.exit(0)

url = 'https://api.deepseek.com/anthropic'
key = None
row = c.execute("SELECT api_key FROM nodes WHERE id=103").fetchone()
if row: key = row[0]
if not key:
    print('ERROR: no api_key found on node 103 to reuse'); sys.exit(1)

c.execute("DELETE FROM nodes WHERE name=?", (name,))
c.execute("INSERT INTO nodes (name,base_url,api_key,extra_headers,priority,enabled,protocol) "
          "VALUES (?,?,?,'{}',15,1,'anthropic')", (name, url, key))
nid = c.execute("SELECT last_insert_rowid()").fetchone()[0]
# Anthropic model ids for deepseek's endpoint
for pub, up in [('deepseek-chat-anthropic', 'deepseek-chat')]:
    c.execute("DELETE FROM model_map WHERE public_name=?", (pub,))
    c.execute("INSERT INTO model_map (public_name,node_id,upstream_model) VALUES (?,?,?)",
              (pub, nid, up))
c.commit()
for r in c.execute("SELECT id,name,protocol,base_url,priority,enabled FROM nodes ORDER BY priority"):
    print(' node:', r)
for r in c.execute("SELECT id,public_name,node_id,upstream_model FROM model_map"):
    print(' map :', r)
c.close()
