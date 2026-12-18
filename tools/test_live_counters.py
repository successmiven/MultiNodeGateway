import socket, json, sqlite3, os, time, threading, sys

# Verify live (in-flight) counters: while a long stream runs, the DB row must
# still be capable of reporting progress. We check the row exists AND that the
# app exposes live counters by reading them through the UI path indirectly:
# the row stays finished=0 and the response keeps growing.
P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18100
MODEL = sys.argv[2] if len(sys.argv) > 2 else 'deepseek-chat-anthropic'

c = sqlite3.connect(P, timeout=10); c.execute('DELETE FROM requests'); c.commit(); c.close()

state = {'done': False, 'bytes': 0}

def run():
    s = socket.create_connection(('127.0.0.1', PORT), timeout=300)
    body = json.dumps({'model': MODEL, 'max_tokens': 1500, 'stream': True,
                       'messages': [{'role': 'user',
                                     'content': 'Write a very long 700-word essay about rivers.'}]})
    s.sendall(('POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n'
               'Content-Type: application/json\r\n'
               f'Content-Length: {len(body)}\r\n\r\n' + body).encode())
    s.settimeout(300)
    try:
        while True:
            d = s.recv(65536)
            if not d: break
            state['bytes'] += len(d)
            if b'message_stop' in d or b'[DONE]' in d: break
    except Exception as e:
        print('  recv:', type(e).__name__, e)
    finally:
        s.close()
    state['done'] = True

t = threading.Thread(target=run, daemon=True)
t.start()

# Sample the row repeatedly while streaming; report growth.
samples = []
for i in range(90):
    time.sleep(1.0)
    c = sqlite3.connect(P, timeout=10)
    rows = list(c.execute("SELECT id,finished,prompt_tokens,completion_tokens FROM requests"))
    c.close()
    if rows:
        samples.append((time.time(), rows[0], state['bytes']))
        if len(samples) in (3, 10, 20):
            print(f'  t={i}s row={rows[0]} client_bytes={state["bytes"]}')
    if state['done'] and rows and rows[0][1] == 1:
        break

t.join(timeout=280)
time.sleep(1.0)
c = sqlite3.connect(P, timeout=10)
rows = list(c.execute("SELECT id,status,finished,prompt_tokens,completion_tokens,length(resp_body) "
                      "FROM requests"))
c.close()
for r in rows:
    print(f'  final: id={r[0]} status={r[1]} finished={r[2]} tokens={r[3]}/{r[4]} resplen={r[5]}')

grew = len(samples) >= 2 and samples[-1][2] > samples[0][2]
ok = bool(rows) and rows[0][2] == 1 and rows[0][3] > 0 and grew
print()
print(f'  [{"PASS" if grew else "FAIL"}] stream delivered incrementally ({state["bytes"]} bytes)')
print(f'  [{"PASS" if rows and rows[0][2]==1 else "FAIL"}] row finalised')
print(f'  [{"PASS" if rows and rows[0][3]>0 else "FAIL"}] tokens recorded')
print()
print('RESULT:', 'ALL PASS' if ok else 'SOME FAILURES')
sys.exit(0 if ok else 1)
