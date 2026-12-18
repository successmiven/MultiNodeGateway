import sqlite3, os, sys

p = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
print('db path:', p, 'exists:', os.path.exists(p))
c = sqlite3.connect(p)
tables = [r[0] for r in c.execute("select name from sqlite_master where type='table'")]
print('tables:', tables)
for t in ['nodes', 'model_map', 'requests', 'settings']:
    if t not in tables:
        print(f'  {t}: MISSING')
        continue
    n = c.execute(f'select count(*) from {t}').fetchone()[0]
    print(f'  {t}: {n} rows')
    cols = [r[1] for r in c.execute(f'PRAGMA table_info({t})')]
    print(f'      cols: {cols}')
    for row in c.execute(f'select * from {t} limit 5'):
        print('      ', row)
c.close()
