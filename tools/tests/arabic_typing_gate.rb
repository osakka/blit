#!/usr/bin/env ruby
# frozen_string_literal: true

# ADR 0241. Arabic typed a letter at a time is drawn as the same words written
# at once: a row's words are made again for every frame. They used to be kept
# from one frame to the next when the same row was drawn, so each new letter
# was joined as the row had been before it.

require 'net/http'
require 'timeout'
require 'tmpdir'
require 'uri'
require_relative 'gate_port'
require_relative 'gate_server'
require_relative 'gate_http'

ROOT = File.expand_path('../..', __dir__)
PORT = gate_port(Integer(ENV.fetch('BLIT_GATE_PORT', '19889'), 10))
BINARY = ENV.fetch('BLIT_GATE_BINARY', File.join(ROOT, 'build/blit/blit-server'))
BASE = URI("http://127.0.0.1:#{PORT}")
TEXT = "\u0645\u0631\u062d\u0628\u0627 \u0628\u0627\u0644\u0639\u0627\u0644\u0645"

def request(method, path, body = nil) = gate_request(BASE, method, path, body)

def fail!(message)
  warn "ARABIC_TYPING_FAIL #{message}"
  exit 1
end

def await(what)
  Timeout.timeout(15) { sleep 0.05 until yield }
rescue Timeout::Error
  fail!("timed out: #{what}")
end

def screenshot = Net::HTTP.get(BASE + '/v1/diagnostics/screenshots/display-1').b

Dir.mktmpdir('blit-arabic-typing') do |work|
  server = gate_spawn({ **gate_display_env, 'BLIT_FONT_ROOT' => File.join(ROOT, 'assets/fonts'),
                        'BLIT_PSF_FONT' => File.join(ROOT, 'assets/fonts/Blit-Terminus16.psf'),
                        'BLIT_LOGIN_AUTOSTART' => '0', 'BLIT_EXPECT_DESKTOP' => '0',
                        'BLIT_SETTINGS_PATH' => File.join(work, 'settings.json') },
                      BINARY, PORT.to_s, out: '/dev/null', err: '/dev/null')
  at_exit do
    Process.kill('TERM', server) rescue nil
    Process.wait(server) rescue nil
  end
  await('the server') { request('GET', '/v1/version').first == 200 rescue false }
  code, = request('PUT', '/v1/fonts', { font_id: 'hack', size_px: 22 })
  fail!("font -> #{code}") unless code == 200

  # The cursor is hidden: under it, its own redraw makes the words again.
  show = lambda do |row, pieces|
    done = File.join(work, "done-#{row}-#{pieces.length}")
    script = File.join(work, 'type.sh')
    File.write(script, "printf '\\033[2J\\033[?25l\\033[#{row};3H'; sleep 0.3\n" +
                       pieces.map { |piece| "printf '%s' '#{piece}'; sleep 0.06\n" }.join +
                       "touch #{done}; sleep 60\n")
    code, session = request('POST', '/v1/terminal-sessions',
                            { command: '/bin/sh', display_id: 'display-1', arguments: [script] })
    fail!("session -> #{code}") unless code == 201
    await('the text') { File.exist?(done) }
    sleep 0.3
    shot = screenshot
    request('DELETE', "/v1/terminal-sessions/#{session['id']}")
    await('the session to end') { request('GET', "/v1/terminal-sessions/#{session['id']}").first == 404 }
    shot
  end
  [1, 10].each do |row|
    typed = show.call(row, TEXT.chars)
    whole = show.call(row, [TEXT])
    lit = whole.byteslice(54..).each_byte.count { |byte| byte > 60 }
    fail!("row #{row}: nothing was drawn") if lit < 300
    different = typed.each_byte.zip(whole.each_byte).count { |a, b| a != b }
    fail!("row #{row}: typed and whole differ in #{different} bytes") unless different.zero?
  end
end
puts "ARABIC_TYPING_PASS backend=#{GATE_BACKEND} rows=1,10 typed=as_written_at_once"
