import sqlite3, os

p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(p, timeout=10)
for k, v in [('port', '9911'), ('authKey', 'testkey123')]:
    c.execute("INSERT INTO settings (k,v) VALUES (?,?) "
              "ON CONFLICT(k) DO UPDATE SET v=excluded.v", (k, v))
c.commit()
print('wrote port=9911 authKey=testkey123')
for row in c.execute("SELECT k,v FROM settings"):
    print('  ', row)
c.close()
