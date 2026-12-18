"""Start a long stream in a daemon thread, screenshot the UI while it is still
in flight, then let the stream finish. Single process so the socket stays valid.
"""
import socket, json, sqlite3, os, time, threading, subprocess, sys

P = os.path.join(os.environ['APPDATA'], 'MultiNodeGateway', 'gateway.db')
PORT = 8787
HERE = os.path.dirname(os.path.abspath(__file__))

c = sqlite3.connect(P, timeout=10); c.execute('DELETE FROM requests'); c.commit(); c.close()

state = {'err': None, 'bytes': 0, 'done': False}

def run():
    try:
        s = socket.create_connection(('127.0.0.1', PORT), timeout=300)
        body = json.dumps({'model': 'gpt-4o',
                           'messages': [{'role': 'user', 'content':
                               'Write a very long detailed 700-word essay about deep sea creatures.'}],
                           'max_tokens': 2500, 'stream': True})
        s.sendall(('POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n'
                   'Content-Type: application/json\r\n'
                   f'Content-Length: {len(body)}\r\n\r\n' + body).encode())
        s.settimeout(300)
        while True:
            d = s.recv(65536)
            if not d or b'[DONE]' in d:
                break
            state['bytes'] += len(d)
        s.close()
    except Exception as e:
        state['err'] = f'{type(e).__name__}: {e}'
    finally:
        state['done'] = True

t = threading.Thread(target=run, daemon=True)
t.start()

# Wait for the in-flight row.
in_flight = False
for i in range(120):
    time.sleep(0.5)
    c = sqlite3.connect(P, timeout=10)
    r = list(c.execute('SELECT finished FROM requests'))
    c.close()
    if r and r[0][0] == 0:
        in_flight = True
        print(f'in-flight row detected at t={i*0.5:.1f}s', flush=True)
        break

if not in_flight:
    print('WARNING: no in-flight row observed', flush=True)

# Let the 3s UI refresh timer pick it up, capture, then wait for completion.
time.sleep(3.5)
print(f'capturing UI (stream done={state["done"]}, bytes={state["bytes"]})', flush=True)
subprocess.run(['powershell', '-NoProfile', '-ExecutionPolicy', 'Bypass',
                '-File', os.path.join(HERE, 'screenshot.ps1'), '-Out', 'live_ui.png'],
               capture_output=True)

t.join(timeout=280)
print(f'stream finished: bytes={state["bytes"]} err={state["err"]}', flush=True)

c = sqlite3.connect(P, timeout=10)
rows = list(c.execute('SELECT id,status,stream,finished,prompt_tokens,completion_tokens,'
                      'length(resp_body) FROM requests'))
c.close()
for r in rows:
    print('final row:', r)
