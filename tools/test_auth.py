import http.client, json, sys

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 9911

def req(method, path, auth=None, body=None, timeout=30):
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=timeout)
    h = {}
    if auth:
        h['Authorization'] = auth
    if body is not None:
        h['Content-Type'] = 'application/json'
        body = json.dumps(body)
    try:
        c.request(method, path, body=body, headers=h)
        r = c.getresponse()
        return r.status, r.read().decode('utf-8', 'replace')[:200]
    except Exception as e:
        return None, f'{type(e).__name__}: {e}'
    finally:
        c.close()

print(f'--- auth enforcement on port {PORT} ---')
print('GET /v1/models  no auth     :', req('GET', '/v1/models'))
print('GET /v1/models  wrong key   :', req('GET', '/v1/models', 'Bearer nope'))
print('GET /v1/models  correct key :', req('GET', '/v1/models', 'Bearer testkey123'))
print('GET /           no auth     :', req('GET', '/'))
print()
print('POST chat       no auth     :', req('POST', '/v1/chat/completions',
      body={'model': 'my-qwen', 'messages': [{'role': 'user', 'content': 'hi'}], 'max_tokens': 4}))
print('POST chat       correct key :', req('POST', '/v1/chat/completions', 'Bearer testkey123',
      body={'model': 'my-qwen', 'messages': [{'role': 'user', 'content': 'hi'}], 'max_tokens': 4}))
