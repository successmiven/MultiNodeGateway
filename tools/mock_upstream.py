"""Mock upstream implementing BOTH APIs, used to verify the Codex path
(/v1/responses) while the real 18100 upstream is offline.

Mimics the real qwen upstream's event shape, including a large final
response.completed event so the usage-parsing fix is exercised end to end.
"""
import json, threading
from http.server import BaseHTTPRequestHandler, HTTPServer

PORT = 18199
BIG_TEXT = 'z' * 40000


class H(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *a):
        pass

    def _json(self, code, obj):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path.endswith('/models'):
            self._json(200, {'object': 'list', 'data': [{'id': 'mock-model', 'object': 'model'}]})
        else:
            self._json(404, {'error': {'message': 'not found'}})

    def do_POST(self):
        n = int(self.headers.get('Content-Length', 0))
        req = json.loads(self.rfile.read(n) or b'{}')

        if self.path.endswith('/responses'):
            if req.get('stream'):
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Transfer-Encoding', 'chunked')
                self.end_headers()

                def send(ev, obj):
                    payload = f'event: {ev}\ndata: {json.dumps(obj)}\n\n'.encode()
                    self.wfile.write(f'{len(payload):x}\r\n'.encode() + payload + b'\r\n')
                    self.wfile.flush()

                rid = 'resp_mock'
                send('response.created', {'type': 'response.created',
                                          'response': {'id': rid, 'object': 'response', 'usage': None}})
                for i in range(5):
                    send('response.output_text.delta',
                         {'type': 'response.output_text.delta', 'delta': f'tok{i} '})
                # Large terminal event carrying usage (the case that used to fail).
                send('response.completed', {'type': 'response.completed', 'response': {
                    'id': rid, 'object': 'response', 'model': req.get('model'),
                    'output': [{'type': 'message', 'content': [
                        {'type': 'output_text', 'text': BIG_TEXT}]}],
                    'usage': {'input_tokens': 77, 'output_tokens': 321,
                              'total_tokens': 398}}})
                self.wfile.write(b'0\r\n\r\n')
                self.wfile.flush()
            else:
                self._json(200, {'id': 'resp_mock', 'object': 'response', 'model': req.get('model'),
                                 'output': [{'type': 'message', 'content': [
                                     {'type': 'output_text', 'text': 'mock answer'}]}],
                                 'usage': {'input_tokens': 12, 'output_tokens': 34}})
        elif self.path.endswith('/chat/completions'):
            if req.get('stream'):
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Transfer-Encoding', 'chunked')
                self.end_headers()

                def csend(obj):
                    payload = f'data: {json.dumps(obj)}\n\n'.encode()
                    self.wfile.write(f'{len(payload):x}\r\n'.encode() + payload + b'\r\n')
                    self.wfile.flush()

                for i in range(3):
                    csend({'choices': [{'delta': {'content': f'c{i} '}}]})
                csend({'choices': [], 'usage': {'prompt_tokens': 21, 'completion_tokens': 43}})
                payload = b'data: [DONE]\n\n'
                self.wfile.write(f'{len(payload):x}\r\n'.encode() + payload + b'\r\n')
                self.wfile.write(b'0\r\n\r\n')
                self.wfile.flush()
            else:
                self._json(200, {'id': 'x', 'object': 'chat.completion',
                                 'choices': [{'message': {'role': 'assistant', 'content': 'ok'}}],
                                 'usage': {'prompt_tokens': 5, 'completion_tokens': 6}})
        else:
            self._json(404, {'error': {'message': 'unknown path ' + self.path}})


if __name__ == '__main__':
    srv = HTTPServer(('127.0.0.1', PORT), H)
    print(f'mock upstream on 127.0.0.1:{PORT}', flush=True)
    srv.serve_forever()
