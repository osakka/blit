#!/usr/bin/env ruby
# frozen_string_literal: true

# A native Hibr desktop is one logical scene delivered through independent
# primary/join PTYs. This gate makes the two PTYs arrive in separate reads,
# then proves Blit holds presentation until both joined surfaces are dirty.
require 'json'
require 'net/http'
require 'fileutils'
require 'uri'
require 'tmpdir'
require_relative 'gate_server'
require_relative 'gate_port'

PORT = gate_port(Integer(ENV.fetch('BLIT_GATE_PORT', '18999'), 10))
ROOT = File.expand_path('../..', __dir__)
# ADR 0216: a private directory, not build/blit/, so two gates that fake the
# desktop cannot replace each other's symlink while both are running. The
# basename must stay 'desktop': the server keys on it.
require 'tmpdir'
FAKE_DESKTOP_DIR = Dir.mktmpdir('blit-fake-desktop')
at_exit { FileUtils.rm_rf(FAKE_DESKTOP_DIR) }
FAKE_DESKTOP = File.join(FAKE_DESKTOP_DIR, 'desktop')
FAKE_DESKTOP_IMPL = File.join(FAKE_DESKTOP_DIR, 'desktop-frame-barrier-gate.sh')
SERVER = ENV.fetch('BLIT_GATE_BINARY', File.join(ROOT, 'build/blit/blit-server'))

FileUtils.mkdir_p(File.dirname(FAKE_DESKTOP))
FileUtils.rm_f(FAKE_DESKTOP)
FileUtils.rm_f(FAKE_DESKTOP_IMPL)
File.write(FAKE_DESKTOP_IMPL, <<~'SH')
  #!/bin/sh
  exec /bin/sh "$@"
SH
FileUtils.chmod(0o755, FAKE_DESKTOP_IMPL)
FileUtils.ln_s(FAKE_DESKTOP_IMPL, FAKE_DESKTOP)

env = {
  **gate_display_env,
  
  'BLIT_PSF_FONT' => ENV.fetch('BLIT_GATE_FONT', File.join(ROOT, 'assets/fonts/Blit-Terminus16.psf')),
  'BLIT_SETTINGS' => 'ignore',
  'BLIT_COMMAND_ALLOWLIST' => FAKE_DESKTOP
}
pid = gate_spawn(env, SERVER, PORT.to_s,
                    out: "#{Dir.tmpdir}/blit-hibr-join-frame-barrier-gate-#{Process.pid}.log",
                    err: [:child, :out])
sessions = []

def request(base, method, path, payload = nil)
  klass = {'GET' => Net::HTTP::Get, 'POST' => Net::HTTP::Post,
           'PUT' => Net::HTTP::Put, 'DELETE' => Net::HTTP::Delete}.fetch(method)
  req = klass.new(base + path)
  if payload
    req['Content-Type'] = 'application/json'
    req.body = JSON.generate(payload)
  end
  response = Net::HTTP.start(req.uri.hostname, req.uri.port,
                             open_timeout: 2, read_timeout: 4) do |http|
    http.request(req)
  end
  [response.code.to_i, response.body.empty? ? {} : JSON.parse(response.body)]
end

def wait_for(base, seconds = 5)
  deadline = Process.clock_gettime(Process::CLOCK_MONOTONIC) + seconds
  loop do
    value = begin
      yield
    rescue StandardError
      nil
    end
    return value if value
    raise 'timed out waiting for frame-barrier evidence' if
      Process.clock_gettime(Process::CLOCK_MONOTONIC) >= deadline

    sleep 0.02
  end
end

base = URI("http://127.0.0.1:#{PORT}")
wait_for(base) { request(base, 'GET', '/v1/version').first == 200 }
original_topology = request(base, 'GET', '/v1/topology').last
original_layout = original_topology.fetch('layout')
panes = request(base, 'PUT', '/v1/topology', {
  'revision' => original_topology.fetch('revision'),
  'layout' => {'columns' => 1, 'rows' => 2}
}).last.fetch('panes').sort_by { |pane| pane.fetch('pixel_region').fetch('y') }
top_pane = panes.fetch(0).fetch('id')
bottom_pane = panes.fetch(1).fetch('id')

create = lambda do |arguments, pane_id|
  code, body = request(base, 'POST', '/v1/terminal-sessions', {
    'command' => FAKE_DESKTOP,
    'arguments' => arguments,
    'surface_mode' => 'terminal',
    'pane_id' => pane_id,
    'surface' => {'width' => 80, 'height' => 24}
  })
  raise "session create failed: #{code} #{body}" unless code == 201
  sessions << body.fetch('id').to_i
  body
end

begin
  # Synchronize producers after both clients exist: the old fixture could
  # present the primary before its peer existed, then correctly time out.
  work = Dir.mktmpdir('blit-barrier')
  p_fifo = File.join(work, 'primary')
  j_fifo = File.join(work, 'joined')
  raise 'cannot create synchronization FIFOs' unless system('mkfifo', p_fifo, j_fifo)
  primary = create.call(['-c', "while read -r n; do printf '\033[2J\033[HPRIMARY %s' \"$n\"; done < '#{p_fifo}'; sleep 30",
                         '--session', 'blit'], bottom_pane)
  join = create.call(['-c', "while read -r n; do sleep 0.004; printf '\033[2J\033[HJOINED %s' \"$n\"; done < '#{j_fifo}'; sleep 30",
                      '--session', 'blit', '--join'], top_pane)
  writers = [p_fifo, j_fifo].map { |fifo| File.open(fifo, 'w') }
  # Both views draw within the few milliseconds a barrier waits only when both
  # programs get a processor in time: a busy host lets one of them come late,
  # and Blit is right to give up on it. So up to ten rounds, one that releases
  # asked for; a barrier that never does fails them all. In every round:
  # nothing rendered while it was closed. A round begins after more than the
  # quiet second that counts a late view in again.
  seen = 0
  release_event = nil
  rounds = 0
  while rounds < 10
    rounds += 1
    writers.each { |writer| writer.puts(rounds); writer.flush }
    events, open_event, release_event = wait_for(base) do
      code, body = request(base, 'GET',
                           '/v1/diagnostics/trace?kind=hibr_frame_barrier&limit=128')
      raise "trace failed: #{code}" unless code == 200
      events = body.fetch('events').select { |event| event.fetch('sequence') > seen }
      open_event = events.find { |event| event.fetch('kind') == 'hibr_frame_barrier' }
      release_event = events.find do |event|
        %w[hibr_frame_barrier_release hibr_frame_barrier_timeout].include?(
          event.fetch('kind')) && event.fetch('sequence') > open_event.fetch('sequence')
      end if open_event
      open_event && release_event ? [events, open_event, release_event] : nil
    end
    between = events.select do |event|
      event.fetch('sequence') > open_event.fetch('sequence') &&
        event.fetch('sequence') < release_event.fetch('sequence')
    end
    if between.any? { |event| event.fetch('kind') == 'render_path' }
      raise 'joined Hibr frame rendered before the barrier released'
    end
    break if release_event.fetch('kind') == 'hibr_frame_barrier_release'
    seen = events.map { |event| event.fetch('sequence') }.max
    sleep 1.2
  end
  raise "barrier did not release after both members arrived, in #{rounds} rounds" unless
    release_event.fetch('kind') == 'hibr_frame_barrier_release'

  puts "HIBR_JOIN_FRAME_BARRIER_PASS primary=#{primary.fetch('id')} " \
       "join=#{join.fetch('id')} release=#{release_event.fetch('kind')} rounds=#{rounds}"
ensure
  sessions.each do |id|
    request(base, 'DELETE', "/v1/terminal-sessions/#{id}")
  rescue StandardError
    nil
  end
  begin
    current = request(base, 'GET', '/v1/topology').last
    request(base, 'PUT', '/v1/topology', {
      'revision' => current.fetch('revision'),
      'layout' => original_layout
    }) if current.fetch('layout') != original_layout
  rescue StandardError
    nil
  end
  Process.kill('TERM', pid) rescue nil
  Process.wait(pid) rescue nil
  FileUtils.rm_f(FAKE_DESKTOP)
  FileUtils.rm_f(FAKE_DESKTOP_IMPL)
  FileUtils.remove_entry(work) if work && File.directory?(work)
end
