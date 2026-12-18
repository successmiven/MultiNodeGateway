import sqlite3, os, sys

# Add (or repoint) a node at the mock upstream so the Responses path can be
# exercised while the real 18100 server is offline.
url = 'http://127.0.0.1:18199/v1'
p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(p, timeout=10)

c.execute("DELETE FROM nodes WHERE id=99")
c.execute("DELETE FROM model_map WHERE node_id=99")
c.execute("INSERT INTO nodes (id,name,base_url,api_key,extra_headers,priority,enabled) "
          "VALUES (99,'mock-upstream',?,'','{}',5,1)", (url,))
c.execute("INSERT INTO model_map (public_name,node_id,upstream_model) VALUES (?,?,?)",
          ('mock-model', 99, 'mock-model'))
c.commit()
for r in c.execute("SELECT id,name,base_url,priority,enabled FROM nodes ORDER BY priority"):
    print(' node:', r)
for r in c.execute("SELECT id,public_name,node_id,upstream_model FROM model_map"):
    print(' map :', r)
c.close()
