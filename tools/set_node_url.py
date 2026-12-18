import sqlite3, os, sys

# Repoint the test node at the upstream that implements the Responses API.
url = sys.argv[1] if len(sys.argv) > 1 else 'http://127.0.0.1:18100/v1'
p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(p, timeout=10)
c.execute("UPDATE nodes SET base_url=? WHERE id=1", (url,))
c.execute("DELETE FROM requests")
c.commit()
for row in c.execute("SELECT id,name,base_url,priority,enabled FROM nodes"):
    print('node:', row)
for row in c.execute("SELECT id,public_name,node_id,upstream_model FROM model_map"):
    print('map :', row)
c.close()
