import sqlite3, os

p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(p, timeout=10)
c.execute("DELETE FROM nodes WHERE id=5")
c.execute("UPDATE nodes SET priority=10 WHERE id=1")
c.execute("DELETE FROM requests")
c.commit()
print('cleaned. nodes:')
for row in c.execute("SELECT id,name,base_url,priority,enabled FROM nodes ORDER BY priority"):
    print('  ', row)
for row in c.execute("SELECT id,public_name,node_id,upstream_model FROM model_map"):
    print('  map:', row)
c.close()
