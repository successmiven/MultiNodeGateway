import sqlite3, os, sys

p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(p, timeout=10)
port = sys.argv[1] if len(sys.argv) > 1 else '8787'
for k, v in [('port', port), ('authKey', ''), ('retriesPerNode', '1')]:
    c.execute("INSERT INTO settings (k,v) VALUES (?,?) "
              "ON CONFLICT(k) DO UPDATE SET v=excluded.v", (k, v))
c.commit()
for row in c.execute("SELECT k,v FROM settings"):
    print(' ', row)
for row in c.execute("SELECT id,name,base_url,priority,enabled FROM nodes"):
    print(' node:', row)
c.close()
