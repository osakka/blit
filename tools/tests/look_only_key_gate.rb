#!/usr/bin/env ruby
# frozen_string_literal: true

# ADR 0249. The look-only key opens the calls marked for it and nothing else.
# Every call in the API's description is tried with it, with every method; the
# ones that answer must be exactly LOOK, here to the word, so adding one to the
# server is a change to this file too.

require 'json'
require 'net/http'
require 'socket'
require 'timeout'
require 'tmpdir'
require 'uri'
require 'yaml'
require_relative 'gate_port'
require_relative 'gate_server'

ROOT = File.expand_path('../..', __dir__)
PORT = gate_port(Integer(ENV.fetch('BLIT_GATE_PORT', '19892'), 10))
BINARY = ENV.fetch('BLIT_GATE_BINARY', File.join(ROOT, 'build/blit/blit-server'))
BASE = URI("http://127.0.0.1:#{PORT}")
LOOK = ['GET /v1/health', 'GET /v1/version'].freeze
FULL = 'full-key-of-the-gate-0123456789-abcdef'
SIGHT = 'look-key-of-the-gate-0123456789-abcdef'
UPDATE = 'update-key-of-the-gate-0123456789-abcd'
METHODS = %w[GET POST PUT PATCH DELETE HEAD OPTIONS].freeze

def fail!(message)
  warn "LOOK_ONLY_KEY_FAIL #{message}"
  exit 1
end

def call(method, path, key, body = nil, headers = {})
  request = Net::HTTPGenericRequest.new(method, !body.nil?, method != 'HEAD', path, headers)
  request['Authorization'] = "Bearer #{key}" if key
  request['Content-Type'] = 'application/json' if body
  request.body = body if body
  answer = Net::HTTP.start(BASE.host, BASE.port, read_timeout: 10) { |http| http.request(request) }
  [answer.code.to_i, answer.body.to_s]
end

DISPLAY = gate_display_env.freeze

def server(work, extra)
  log = File.join(work, "log-#{rand(1 << 30)}")
  pid = gate_spawn({ **DISPLAY, 'BLIT_PSF_FONT' => File.join(ROOT, 'assets/fonts/Blit-Terminus16.psf'),
                     'BLIT_LOGIN_AUTOSTART' => '0', 'BLIT_EXPECT_DESKTOP' => '0', 'BLIT_AUTH_TOKEN' => FULL,
                     'BLIT_UPDATE_TOKEN' => UPDATE,
                     'BLIT_SETTINGS_PATH' => File.join(work, 'settings.json'), **extra },
                   BINARY, PORT.to_s, out: log, err: log)
  begin
    Timeout.timeout(15) { sleep 0.05 until (call('GET', '/v1/version', extra.fetch('BLIT_AUTH_TOKEN', FULL)).first == 200 rescue false) }
    yield log
  ensure
    Process.kill('TERM', pid) rescue nil
    Process.wait(pid) rescue nil
  end
  File.read(log)
end

document = YAML.safe_load(File.read(File.join(ROOT, 'openapi/blit-0.1.yaml')), aliases: true)
marked = document['paths'].flat_map do |path, calls|
  calls.select { |_, one| one.is_a?(Hash) && one['x-look-only-key'] }.map { |method, _| "#{method.upcase} #{path}" }
end
fail!("the API's description marks #{marked.sort.inspect}") unless marked.sort == LOOK
paths = document['paths'].keys.map do |path|
  path.gsub('{display_id}', 'display-1').gsub(/\{[^}]+\}/, '1')
end
paths += ['/', '/v1', '/v1/', '/v1/version/', '/v1/version?x=1', '/v1/health/../diagnostics', '/v1//version',
          '/v1/displays/display-1', '/V1/VERSION', '/v1/version%00', '/v1/nothing']

Dir.mktmpdir('blit-look-only-key') do |work|
  tried = 0
  text = server(work, 'BLIT_LOOK_TOKEN' => SIGHT) do
    # A session for the calls that name one, its environment kept.
    code, session = call('POST', '/v1/terminal-sessions', FULL,
                         JSON.generate(command: '/bin/sh', display_id: 'display-1',
                                       arguments: ['-c', "env > #{work}/env; sleep 60"]))
    fail!("session -> #{code}") unless code == 201
    Timeout.timeout(10) { sleep 0.05 until File.size?("#{work}/env") }
    fail!('a session is given the look-only key') if File.read("#{work}/env").include?(SIGHT) ||
                                                     File.read("#{work}/env").include?('BLIT_LOOK_TOKEN')
    before = call('GET', '/v1/settings', FULL)
    answered = []
    paths.each do |path|
      METHODS.each do |method|
        code, = call(method, path, SIGHT, %w[POST PUT PATCH].include?(method) ? '{}' : nil)
        tried += 1
        if code == 200 then answered << "#{method} #{path}"
        elsif code != 403 then fail!("#{method} #{path} -> #{code}, not 403")
        end
      end
    end
    fail!("it opens #{answered.sort.inspect}") unless answered.sort == LOOK
    # The routes with ways in of their own: uploads, a stream, a screenshot.
    { 'an update' => ['POST', '/v1/control/update', 'x' * 64, { 'X-Blit-Update-Token' => UPDATE }],
      'a glyph set' => ['PUT', '/v1/fonts/glyphs/system/x', 'x' * 64, {}],
      'the stream' => ['GET', '/v1/stream', nil, { 'Upgrade' => 'websocket', 'Connection' => 'Upgrade',
                                                    'Sec-WebSocket-Version' => '13',
                                                    'Sec-WebSocket-Key' => 'dGhlIHNhbXBsZSBub25jZQ==' }],
      'a screenshot' => ['GET', '/v1/diagnostics/screenshots/display-1?cached=1', nil, {}] }.each do |name, (method, path, body, headers)|
      code, = call(method, path, SIGHT, body, headers)
      fail!("#{name} -> #{code}, not 403") unless code == 403
    end
    fail!('something was changed with it') unless call('GET', '/v1/settings', FULL) == before &&
                                                  call('GET', "/v1/terminal-sessions/#{JSON.parse(session)['id']}", FULL).first == 200
    fail!('a wrong key') unless call('GET', '/v1/version', "#{SIGHT}x").first == 401 &&
                                call('GET', '/v1/version', SIGHT[0..-2]).first == 401 &&
                                call('GET', '/v1/version', nil).first == 401
    # By hand on one socket: a second request, two keys, half a body.
    raw = lambda do |text|
      TCPSocket.open(BASE.host, BASE.port) do |socket|
        socket.write(text)
        socket.close_write
        Timeout.timeout(8) { socket.read }
      end
    end
    look = "Host: x\r\nAuthorization: Bearer #{SIGHT}\r\n"
    full = "Authorization: Bearer #{FULL}\r\n"
    { 'a second request' => "GET /v1/version HTTP/1.1\r\n#{look}\r\nGET /v1/settings HTTP/1.1\r\nHost: x\r\n#{full}\r\n",
      'the full key second' => "GET /v1/settings HTTP/1.1\r\n#{look}#{full}\r\n",
      'the full key in the body' => "POST /v1/control/shutdown HTTP/1.1\r\n#{look}Content-Length: 80\r\n\r\n#{full}\r\n",
      'half a body' => "POST /v1/terminal-sessions HTTP/1.1\r\n#{look}Content-Length: 4000\r\n\r\n{\"command\":" }.each do |name, sent|
      answer = raw.call(sent)
      fail!("#{name}: #{answer[0, 80].inspect}") if answer.scan('HTTP/1.1 ').length != 1 || answer.include?('"document"')
      fail!("#{name}: #{answer[0, 40].inspect}") unless answer.start_with?(name == 'a second request' ? 'HTTP/1.1 200' : 'HTTP/1.1 403')
    end
    health = JSON.parse(call('GET', '/v1/health', SIGHT).last)
    fail!("health #{health}") unless health.reject { |k, _| k == 'uptime_ms' } ==
                                     { 'status' => 'ok', 'displays' => [{ 'name' => 'DP-1', 'width' => 1024, 'height' => 768,
                                                                          'fault' => false }] }
    # What it shows does not move with a person at the machine. That keys were
    # pressed and frames drawn meanwhile is read with the full key.
    seen = -> { ['/v1/version', '/v1/health'].map { |p| JSON.parse(call('GET', p, SIGHT).last).reject { |k, _| k == 'uptime_ms' } } }
    work_done = -> { JSON.parse(call('GET', '/v1/diagnostics/runtime', FULL).last)['performance'].values_at('input_events', 'frames') }
    quiet = seen.call
    was = work_done.call
    [{ kind: 'key', code: 30, value: 1 }, { kind: 'key', code: 30, value: 0 },
     { kind: 'pointer_motion', x: 200, y: 200 }].each do |event|
      code, answer = call('POST', '/v1/input/inject', FULL, JSON.generate(event))
      fail!("#{event} -> #{code} #{answer[0, 120]}") unless code / 100 == 2
    end
    code, = call('POST', '/v1/terminal-sessions', FULL,
                 JSON.generate(command: '/bin/sh', display_id: 'display-1', arguments: ['-c', 'seq 200; sleep 60']))
    fail!("a second session -> #{code}") unless code == 201
    Timeout.timeout(10) { sleep 0.05 until (now = work_done.call) && now[0] > was[0] && now[1] > was[1] }
    fail!('its answers show that something is typed or runs') unless seen.call == quiet
    # Many monitors leave the cable when they are switched off: Blit's own
    # answer changes, this one does not.
    state = DISPLAY.fetch('BLIT_DRM_MOCK_STATE')
    connected = File.read(state)
    count = -> { JSON.parse(call('GET', '/v1/displays', FULL).last)['count'] }
    [["0 0 0 0\n", 0], [connected, 1]].each do |plugged, displays|
      File.write("#{state}.new", plugged)
      File.rename("#{state}.new", state)
      Timeout.timeout(15) { sleep 0.1 until count.call == displays }
      fail!("its answers show that a display #{displays.zero? ? 'went' : 'came'}: #{seen.call}") unless seen.call == quiet
    end
    sleep 1.1   # what was not said is said with the next call, a second later
    call('GET', '/v1/version', SIGHT)
  end
  # Each call a line, but no more than 20 a second: the rest are counted.
  lines = text.lines.grep(/look-only key from/)
  more = text.scan(/look-only key: (\d+) more calls in the seconds before$/).sum { |n,| n.to_i }
  fail!("#{lines.length} lines and #{more} more in the log for more than #{tried} calls") unless lines.length + more > tried
  fail!('the log is not held to 20 lines a second') unless more.positive?
  fail!('the log names no caller') unless lines.all? { |line| line.match?(%r{\Ablit: look-only key from 127\.0\.0\.1: (/v1/\S+|a call that does not exist) (answered|refused)$}) }
  fail!('a key is in the log') if [FULL, SIGHT, UPDATE].any? { |key| text.include?(key) }

  # A display that cannot be driven is a fault, and says so.
  server(work, 'BLIT_LOOK_TOKEN' => SIGHT, 'BLIT_DRM_DEVICE' => File.join(work, 'none')) do
    health = JSON.parse(call('GET', '/v1/health', SIGHT).last)
    fail!("with no display device: #{health}") unless health['status'] == 'degraded' && health['displays'].empty?
  end

  # Off unless set, and a key that could be more, or guessed, is none.
  { 'unset' => {}, 'short' => { 'BLIT_LOOK_TOKEN' => 'short' }, 'the full key' => { 'BLIT_LOOK_TOKEN' => FULL },
    'the update key' => { 'BLIT_LOOK_TOKEN' => UPDATE }, 'too long' => { 'BLIT_LOOK_TOKEN' => 'x' * 300 } }.each do |name, extra|
    said = server(work, extra) do
      key = extra.fetch('BLIT_LOOK_TOKEN', SIGHT)
      code, = call('GET', '/v1/version', key)
      fail!("#{name}: -> #{code}") unless code == (key == FULL ? 200 : 401)
      fail!("#{name}: the full key lost something") unless call('GET', '/v1/settings', FULL).first == 200
    end
    fail!("#{name}: nothing said") unless name == 'unset' || said.include?('blit: look-only key off: ')
  end
  puts "LOOK_ONLY_KEY_PASS opens=#{LOOK.length} tried=#{tried} log=counted off=unset,short,long,shared session=not_given"
end
