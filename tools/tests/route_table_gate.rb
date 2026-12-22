#!/usr/bin/env ruby
# frozen_string_literal: true

# A path is matched whole (#227). The old chain compared prefixes and read the
# session's number up to the first other character, so DELETE
# /v1/terminal-sessions/1/graphic -- a letter short of /graphics -- ended the
# program in session 1.

require 'json'
require 'net/http'
require 'timeout'
require 'tmpdir'
require_relative 'gate_port'
require_relative 'gate_server'

ROOT = File.expand_path('../..', __dir__)
PORT = gate_port(Integer(ENV.fetch('BLIT_GATE_PORT', '19578'), 10))
BINARY = ENV.fetch('BLIT_GATE_BINARY', File.join(ROOT, 'build/blit/blit-server'))

def check(ok, why)
  raise "ROUTE_TABLE_FAIL #{why}" unless ok
end

def request(method, path, body = nil)
  req = Net::HTTPGenericRequest.new(method, !body.nil?, true, path)
  req['Content-Type'] = 'application/json'
  req.body = JSON.generate(body) if body
  response = Net::HTTP.start('127.0.0.1', PORT, read_timeout: 10) { |http| http.request(req) }
  [response.code.to_i, (JSON.parse(response.body) rescue nil)]
end

Dir.mktmpdir('blit-route-table') do |work|
  env = gate_display_env.merge(
    'BLIT_PSF_FONT' => File.join(ROOT, 'assets/fonts/Blit-Terminus16.psf'),
    'BLIT_LOGIN_AUTOSTART' => '0', 'BLIT_EXPECT_DESKTOP' => '0', 'BLIT_AUTH_TOKEN' => '',
    'BLIT_SETTINGS_PATH' => File.join(work, 'settings.json'))
  pid = gate_spawn(env, BINARY, PORT.to_s, out: File::NULL, err: File::NULL)
  begin
    Timeout.timeout(15) { sleep 0.1 until (request('GET', '/v1/version').first rescue nil) == 200 }
    code, session = request('POST', '/v1/terminal-sessions', { command: '/bin/cat', display_id: 'display-1' })
    check(code == 201, "session -> #{code}")
    path = "/v1/terminal-sessions/#{session.fetch('id')}"
    refused = 0
    ['/graphic', '/graphicss', '/input', '/x', '/'].each do |tail|
      code, problem = request('DELETE', path + tail)
      check(code == 405 && problem['code'] == 'method_not_allowed', "DELETE #{path + tail} -> #{code}")
      refused += 1
    end
    ['/input', '/nope', '/'].each do |tail|
      code, problem = request('GET', path + tail)
      check(code == 404 && problem['code'] == 'route_not_found', "GET #{path + tail} -> #{code}")
      refused += 1
    end
    code, still = request('GET', path)
    check(code == 200 && still['state'] == 'running', "the session after them -> #{code} #{still && still['state']}")
    check(request('DELETE', "#{path}/graphics").first == 200, 'the real DELETE graphics')
    check(request('GET', '/v1/version?x=1').first == 404, 'a query string where none is taken')
    check(request('GET', '/v1/diagnostics/trace?limit=1').first == 200, 'a query string where one is')
    check(request('DELETE', path).first == 204 && request('GET', path).first == 404, 'the real DELETE')
    puts "ROUTE_TABLE_PASS refused=#{refused} session=survived"
  ensure
    Process.kill('TERM', pid) rescue nil
    Process.wait(pid) rescue nil
  end
end
