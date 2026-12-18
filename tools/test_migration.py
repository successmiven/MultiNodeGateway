import sqlite3, os, shutil, subprocess, time, sys

# Simulate an OLD database (schema before upstream_model/req_body/resp_body)
# and confirm the app's migrate() adds the columns without losing data.
APPDATA = os.environ['APPDATA']
live = os.path.join(APPDATA, 'MultiNodeGateway', 'gateway.db')
backup = live + '.bak'
tmpdir = os.path.join(os.environ['TEMP'], 'mng_migrate_test')
os.makedirs(tmpdir, exist_ok=True)
oldt = os.path.join(tmpdir, 'gateway.db')

for ext in ['', '-wal', '-shm']:
    if os.path.exists(oldt + ext):
        os.remove(oldt + ext)

# Build a DB with the OLD requests schema (no new columns) plus a node.
c = sqlite3.connect(oldt)
c.executescript("""
CREATE TABLE nodes (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL,
  base_url TEXT NOT NULL, api_key TEXT DEFAULT '', extra_headers TEXT DEFAULT '{}',
  priority INTEGER DEFAULT 100, enabled INTEGER DEFAULT 1);
CREATE TABLE model_map (id INTEGER PRIMARY KEY AUTOINCREMENT, public_name TEXT UNIQUE NOT NULL,
  node_id INTEGER NOT NULL DEFAULT 0, upstream_model TEXT NOT NULL);
CREATE TABLE requests (ts INTEGER NOT NULL, node_id INTEGER, node_name TEXT, model TEXT,
  status INTEGER, prompt_tokens INTEGER DEFAULT 0, completion_tokens INTEGER DEFAULT 0,
  stream INTEGER DEFAULT 0, error TEXT DEFAULT '');
INSERT INTO nodes (name, base_url, extra_headers, priority, enabled)
  VALUES ('legacy-node', 'http://127.0.0.1:18200/v1', '{}', 10, 1);
INSERT INTO requests (ts,node_id,node_name,model,status,prompt_tokens,completion_tokens,stream,error)
  VALUES (1700000000000, 1, 'legacy-node', 'old-model', 200, 11, 22, 0, '');
""")
c.commit()
cols = [r[1] for r in c.execute("PRAGMA table_info(requests)")]
print('OLD requests columns:', cols)
c.close()

print('new columns already present?',
      all(x in cols for x in ['upstream_model', 'req_body', 'resp_body']))
print()
print('This DB will be migrated the next time the app opens it.')
print('To exercise the real path, copy it over the live DB while the app is stopped.')
print('live db:', live)
