import sqlite3, os, time, sys

# Insert rows with large token counts to exercise the K/M formatting, and a
# target row we will delete via the context menu.
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
c = sqlite3.connect(P, timeout=10)
c.execute("DELETE FROM requests")
now = int(time.time() * 1000)

rows = [
    # (model, upstream, node, status, ptok, ctok, stream, finished, err)
    ('fmt-1.2k', 'up', 'nodeA', 200, 800, 1234, 0, 1, ''),
    ('fmt-12k',  'up', 'nodeA', 200, 5000, 12345, 0, 1, ''),
    ('fmt-1.5M', 'up', 'nodeB', 200, 900000, 1500000, 0, 1, ''),
    ('fmt-42M',  'up', 'nodeB', 200, 40000000, 2500000, 1, 1, ''),
    ('DELETE-ME', 'up', 'nodeC', 200, 10, 20, 0, 1, ''),
]
for i, (m, up, nd, st, p, ct, sm, fin, err) in enumerate(rows):
    c.execute("INSERT INTO requests (ts,node_id,node_name,model,status,prompt_tokens,"
              "completion_tokens,stream,error,upstream_model,req_body,resp_body,finished) "
              "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
              (now - (len(rows) - i) * 60000, 1, nd, m, st, p, ct, sm, err, up,
               '{"a":1}', '{"ok":true}', fin))
c.commit()
print("inserted", len(rows), "rows")
for r in c.execute("SELECT id,model,prompt_tokens,completion_tokens FROM requests ORDER BY ts DESC"):
    print("  ", r)
c.close()
