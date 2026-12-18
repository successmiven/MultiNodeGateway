"""Mock Anthropic upstream (/v1/messages), used to verify the gateway's
OpenAI-client -> Anthropic-node conversion (ConvDir::OpenAIToAnthropic) while
no real anthropic-protocol node is reachable.

Prints each received request (method/path/headers-of-interest/body) to stdout
so the converted request shape can be inspected. Serves both non-streaming
(including a thinking block + a tool call) and streaming Anthropic SSE.

Port: 18198 (mock_upstream.py owns 18199).
"""
import json, sys
from http.server import BaseHTTPRequestHandler, HTTPServer

PORT = 18198


class H(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *a):
        pass

    def _sse_headers(self):
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Transfer-Encoding', 'chunked')
        self.end_headers()

    def _sse(self, event, obj):
        payload = f'event: {event}\ndata: {json.dumps(obj, ensure_ascii=False)}\n\n'.encode('utf-8')
        self.wfile.write(f'{len(payload):x}\r\n'.encode() + payload + b'\r\n')
        self.wfile.flush()

    def _json(self, code, obj):
        body = json.dumps(obj, ensure_ascii=False).encode('utf-8')
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        n = int(self.headers.get('Content-Length', 0))
        raw = self.rfile.read(n) or b'{}'
        try:
            req = json.loads(raw)
        except Exception:
            req = {}
        print(f'--- {self.command} {self.path} '
              f'x-api-key={self.headers.get("x-api-key")} '
              f'anthropic-version={self.headers.get("anthropic-version")}', flush=True)
        print('body:', json.dumps(req, ensure_ascii=False)[:2000], flush=True)

        if not self.path.endswith('/messages'):
            self._json(404, {'type': 'error', 'error': {'type': 'not_found_error',
                                                         'message': 'unknown path ' + self.path}})
            return

        def _has_calltool(messages):
            for m in (messages or []):
                c = m.get('content') if isinstance(m, dict) else None
                if isinstance(c, str):
                    if 'CALLTOOL' in c:
                        return True
                elif isinstance(c, list):
                    for b in c:
                        if isinstance(b, dict) and b.get('type') == 'text' and 'CALLTOOL' in b.get('text', ''):
                            return True
            return False
        want_tool = _has_calltool(req.get('messages'))

        if req.get('stream'):
            self._sse_headers()
            self._sse('message_start', {'type': 'message_start', 'message': {
                'id': 'msg_mock', 'type': 'message', 'role': 'assistant',
                'model': req.get('model', 'mock-anthropic'), 'content': [],
                'stop_reason': None, 'stop_sequence': None,
                'usage': {'input_tokens': 15, 'output_tokens': 1}}})
            self._sse('content_block_start', {'type': 'content_block_start', 'index': 0,
                                              'content_block': {'type': 'thinking', 'thinking': ''}})
            for part in ('mock ', 'thinking ', 'stream'):
                self._sse('content_block_delta', {'type': 'content_block_delta', 'index': 0,
                                                  'delta': {'type': 'thinking_delta', 'thinking': part}})
            self._sse('content_block_stop', {'type': 'content_block_stop', 'index': 0})
            self._sse('content_block_start', {'type': 'content_block_start', 'index': 1,
                                              'content_block': {'type': 'text', 'text': ''}})
            for i, part in enumerate(['Hello', ' from', ' mock', ' anthropic', ' stream']):
                self._sse('content_block_delta', {'type': 'content_block_delta', 'index': 1,
                                                  'delta': {'type': 'text_delta', 'text': part}})
            if want_tool:
                self._sse('content_block_stop', {'type': 'content_block_stop', 'index': 1})
                self._sse('content_block_start', {'type': 'content_block_start', 'index': 2,
                                                  'content_block': {'type': 'tool_use', 'id': 'toolu_mock1',
                                                                    'name': 'get_time', 'input': {}}})
                for part in ['{"city":', '"Beijing"}']:
                    self._sse('content_block_delta', {'type': 'content_block_delta', 'index': 2,
                                                      'delta': {'type': 'input_json_delta',
                                                                'partial_json': part}})
                self._sse('content_block_stop', {'type': 'content_block_stop', 'index': 2})
                stop_reason = 'tool_use'
            else:
                self._sse('content_block_stop', {'type': 'content_block_stop', 'index': 1})
                stop_reason = 'end_turn'
            self._sse('message_delta', {'type': 'message_delta',
                                        'delta': {'stop_reason': stop_reason, 'stop_sequence': None},
                                        'usage': {'output_tokens': 42}})
            self._sse('message_stop', {'type': 'message_stop'})
            self.wfile.write(b'0\r\n\r\n')
            self.wfile.flush()
        else:
            content = [{'type': 'thinking', 'thinking': 'mock thinking body', 'signature': ''},
                       {'type': 'text', 'text': 'Hello from mock anthropic non-stream'}]
            stop_reason = 'end_turn'
            if want_tool:
                content.append({'type': 'tool_use', 'id': 'toolu_mock2', 'name': 'get_time',
                                'input': {'city': 'Shanghai'}})
                stop_reason = 'tool_use'
            self._json(200, {'id': 'msg_mock', 'type': 'message', 'role': 'assistant',
                             'model': req.get('model', 'mock-anthropic'), 'content': content,
                             'stop_reason': stop_reason, 'stop_sequence': None,
                             'usage': {'input_tokens': 15, 'output_tokens': 42}})


if __name__ == '__main__':
    print(f'mock anthropic upstream on 127.0.0.1:{PORT}', flush=True)
    HTTPServer(('127.0.0.1', PORT), H).serve_forever()