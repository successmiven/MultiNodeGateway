import sqlite3, os, sys

# Register (or update) the remote HTTPS MaaS node and its model binding.
p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(p, timeout=10)

name = 'xf-yun-maas'
url = 'https://maas-api.cn-huabei-1.xf-yun.com/v2'
key = 'ak-0d504a70e939f8e9e9c72a84750ce91c'
model = 'spark-x2.5-4b'

c.execute("DELETE FROM nodes WHERE name=?", (name,))
c.execute("INSERT INTO nodes (name,base_url,api_key,extra_headers,priority,enabled) "
          "VALUES (?,?,?,'{}',20,1)", (name, url, key))
nid = c.execute("SELECT last_insert_rowid()").fetchone()[0]
c.execute("DELETE FROM model_map WHERE public_name=?", (model,))
c.execute("INSERT INTO model_map (public_name,node_id,upstream_model) VALUES (?,?,?)",
          (model, nid, model))
c.commit()
for r in c.execute("SELECT id,name,base_url,substr(api_key,1,12)||'...',priority,enabled FROM nodes ORDER BY priority"):
    print(' node:', r)
for r in c.execute("SELECT id,public_name,node_id,upstream_model FROM model_map"):
    print(' map :', r)
c.close()
