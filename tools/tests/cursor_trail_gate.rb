#!/usr/bin/env ruby
# frozen_string_literal: true

# Gitea #238. A cursor that moved is drawn where it is and nowhere else,
# whatever moved it. Each case shows the cursor on a blank screen, lets a frame
# be drawn, moves it once, and finds every cell that is a solid block.

require 'net/http'
require 'timeout'
require 'tmpdir'
require 'uri'
require_relative 'gate_port'
require_relative 'gate_server'
require_relative 'gate_bmp'
require_relative 'gate_http'

ROOT = File.expand_path('../..', __dir__)
PORT = gate_port(Integer(ENV.fetch('BLIT_GATE_PORT', '19890'), 10))
BINARY = ENV.fetch('BLIT_GATE_BINARY', File.join(ROOT, 'build/blit/blit-server'))
BASE = URI("http://127.0.0.1:#{PORT}")
CELL_W = 8
CELL_H = 16
START = [20, 6].freeze # column, row, from 1

# name => [bytes, the cell the cursor ends on]
MOVES = {
  'CUP' => ['\033[10;3H', [3, 10]], 'HVP' => ['\033[12;9f', [9, 12]],
  'CUU' => ['\033[2A', [20, 4]], 'CUD' => ['\033[2B', [20, 8]],
  'CUF' => ['\033[3C', [23, 6]], 'CUB' => ['\033[3D', [17, 6]],
  'CHA' => ['\033[5G', [5, 6]], 'VPA' => ['\033[9d', [20, 9]],
  'HPR' => ['\033[4a', [24, 6]], 'VPR' => ['\033[4e', [20, 10]],
  'CNL' => ['\033[2E', [1, 8]], 'CPL' => ['\033[2F', [1, 4]],
  'CHT' => ['\033[I', [25, 6]], 'CBT' => ['\033[Z', [17, 6]],
  'HT' => ['\t', [25, 6]], 'BS' => ['\b', [19, 6]],
  'CR' => ['\r', [1, 6]], 'LF' => ['\n', [20, 7]],
  'IND' => ['\033D', [20, 7]], 'RI' => ['\033M', [20, 5]], 'NEL' => ['\033E', [1, 7]],
  'DECRC' => ['\0338', [2, 2]], 'SCORC' => ['\033[u', [2, 2]],
  'DECSTBM' => ['\033[3;20r', [1, 1]],
  'DECSTBM, origin mode' => ['\033[?6h\033[3;20r', [1, 3]], 'hidden' => ['\033[?25l', nil],
  'there and back' => ['\033[10;3H\033[6;20H', [20, 6]],
  'held update' => ['\033[?2026h\033[10;3H\033[?2026l', [3, 10]]
}.freeze

def request(method, path, body = nil) = gate_request(BASE, method, path, body)

def fail!(message)
  warn "CURSOR_TRAIL_FAIL #{message}"
  exit 1
end

def await(what, seconds = 15)
  Timeout.timeout(seconds) { sleep 0.03 until yield }
rescue Timeout::Error
  fail!("timed out: #{what}")
end

# Every solid cell of the first 40 columns and 24 rows, from 1.
def blocks
  shot = Net::HTTP.get(BASE + '/v1/diagnostics/screenshots/display-1')
  (0...24).to_a.product((0...40).to_a).filter_map do |row, column|
    solid = [[0, 0], [CELL_W - 1, 0], [3, 8], [0, CELL_H - 1], [CELL_W - 1, CELL_H - 1]].all? do |x, y|
      gate_pixel_rgb24(shot, column * CELL_W + x, row * CELL_H + y) != 0
    end
    [column + 1, row + 1] if solid
  end
end

Dir.mktmpdir('blit-cursor-trail') do |work|
  server = gate_spawn({ **gate_display_env,
                        'BLIT_PSF_FONT' => File.join(ROOT, 'assets/fonts/Blit-Terminus16.psf'),
                        'BLIT_LOGIN_AUTOSTART' => '0', 'BLIT_EXPECT_DESKTOP' => '0',
                        'BLIT_SETTINGS_PATH' => File.join(work, 'settings.json') },
                      BINARY, PORT.to_s, out: '/dev/null', err: '/dev/null')
  at_exit do
    Process.kill('TERM', server) rescue nil
    Process.wait(server) rescue nil
  end
  await('the server') { request('GET', '/v1/version').first == 200 rescue false }

  # One session for all: \033c, a saved cursor at 2,2, then the start.
  script = File.join(work, 'moves.sh')
  wait = ->(file) { "while [ ! -e #{work}/#{file} ]; do sleep 0.02; done\n" }
  File.write(script, "stty raw -echo\n" + MOVES.values.each_with_index.map do |(bytes, _), i|
    wait.("start#{i}") + "printf '\\033c\\033[2;2H\\0337\\033[s\\033[#{START[1]};#{START[0]}H'\n" +
      wait.("move#{i}") + "printf '#{bytes}'\n"
  end.join + "sleep 60\n")
  code, = request('POST', '/v1/terminal-sessions',
                  { command: '/bin/sh', display_id: 'display-1', arguments: [script] })
  fail!("session -> #{code}") unless code == 201
  failures = []
  MOVES.each_with_index do |(name, (_, expected)), i|
    File.write(File.join(work, "start#{i}"), '')
    await("#{name}: the cursor at the start") { blocks == [START] }
    File.write(File.join(work, "move#{i}"), '')
    wanted = [expected].compact
    # A cursor meant to stay is looked at once, after time for a frame.
    sleep 0.3 if expected == START
    seen = nil
    begin
      # Where, not how soon: two seconds were too few once on a loaded host.
      Timeout.timeout(15) { sleep 0.03 until (seen = blocks) == wanted }
    rescue Timeout::Error
      failures << "#{name}: cursor drawn at #{seen.inspect}, expected #{wanted.inspect}"
    end
  end
  failures.each { |failure| warn "CURSOR_TRAIL_FAIL #{failure}" }
  exit 1 unless failures.empty?
end
puts "CURSOR_TRAIL_PASS backend=#{GATE_BACKEND} moves=#{MOVES.length} cursors=1"
