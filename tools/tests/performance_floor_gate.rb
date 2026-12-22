#!/usr/bin/env ruby
# frozen_string_literal: true

# Throughput and idle floors (#223). A change that makes terminal output or a
# still screen dearer fails here.
#
#   * scrolling text against the same text on a page that does not scroll:
#     a ratio of two figures from one process, so it holds on any host
#   * wake-ups a second of a server with nothing to do, with and without
#     silent sessions
#
# The absolute figures are printed for the release manifest, not asserted:
# they belong to the host.

require 'json'
require 'net/http'
require 'open3'
require 'timeout'
require 'tmpdir'
require_relative 'build_flags'
require_relative 'gate_port'
require_relative 'gate_server'

SCROLL_RATIO_FLOOR = 0.005
IDLE_WAKES_CEILING = 130

ROOT = File.expand_path('../..', __dir__)
PORT = gate_port(Integer(ENV.fetch('BLIT_GATE_PORT', '19569'), 10))
BINARY = ENV.fetch('BLIT_GATE_BINARY', File.join(ROOT, 'build/blit/blit-server'))

def check(ok, why)
  raise "PERFORMANCE_FLOOR_FAIL #{why}" unless ok
end

def request(method, path, body = nil)
  req = { 'GET' => Net::HTTP::Get, 'POST' => Net::HTTP::Post }.fetch(method).new(path)
  req['Content-Type'] = 'application/json'
  req.body = JSON.generate(body) if body
  Net::HTTP.start('127.0.0.1', PORT, read_timeout: 20) { |http| http.request(req) }.code.to_i
end

def wakes(pid)
  File.read("/proc/#{pid}/status")[/^voluntary_ctxt_switches:\s+(\d+)/, 1].to_i
end

def wakes_per_second(pid, seconds = 5)
  before = wakes(pid)
  sleep seconds
  (wakes(pid) - before) / seconds.to_f
end

Dir.mktmpdir('blit-performance-floor') do |work|
  probe = File.join(work, 'probe')
  Dir.chdir(ROOT) do
    check(system('tcc', '-O2', '-std=c99', *BuildFlags.cflags('server'),
                 'tools/tests/performance_floor_gate.c', *BuildFlags.server_sources,
                 *BuildFlags.libs('server'), '-o', probe), 'the probe does not compile')
  end
  out, status = Open3.capture2(probe)
  check(status.success?, 'the probe failed')
  figures = out.lines.to_h { |line| name, value = line.split; [name, value.to_f] }
  puts out.lines.map(&:chomp).join('  ')
  ratio = figures.fetch('scroll') / figures.fetch('page')
  check(ratio >= SCROLL_RATIO_FLOOR,
        format('scrolling runs at %.3f of a still page, floor %.3f', ratio, SCROLL_RATIO_FLOOR))

  env = gate_display_env.merge(
    'BLIT_PSF_FONT' => File.join(ROOT, 'assets/fonts/Blit-Terminus16.psf'),
    'BLIT_LOGIN_AUTOSTART' => '0', 'BLIT_EXPECT_DESKTOP' => '0', 'BLIT_AUTH_TOKEN' => '',
    'BLIT_SETTINGS_PATH' => File.join(work, 'settings.json'))
  pid = gate_spawn(env, BINARY, PORT.to_s, out: File::NULL, err: File::NULL)
  begin
    Timeout.timeout(15) { sleep 0.1 until (request('GET', '/v1/version') rescue nil) == 200 }
    sleep 2
    empty = wakes_per_second(pid)
    4.times do
      code = request('POST', '/v1/terminal-sessions',
                     { command: '/bin/sh', display_id: 'display-1', arguments: ['-c', 'sleep 600'] })
      check(code == 201, "session -> #{code}")
    end
    sleep 2
    silent = wakes_per_second(pid)
    puts format('idle_wakes_per_second %.1f  with_four_silent_sessions %.1f', empty, silent)
    check([empty, silent].max <= IDLE_WAKES_CEILING,
          format('%.1f wake-ups a second with nothing to do, ceiling %d', [empty, silent].max, IDLE_WAKES_CEILING))
  ensure
    Process.kill('TERM', pid) rescue nil
    Process.wait(pid) rescue nil
  end
end
puts 'PERFORMANCE_FLOOR_PASS'
