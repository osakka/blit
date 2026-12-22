#!/usr/bin/env ruby
# frozen_string_literal: true

# A character two cells wide has one background. Its second cell used to keep
# the terminal's default colour whatever the first had, so an emoji on a
# coloured bar was half on the bar and half on black (owner, 2026-12-22).
# Read from the cells and from the pixels: a colour behind it and inverse, an
# emoji and a CJK character, a cluster that turns wide after its first
# character, written by a program and through the API. And wide characters
# written over others one cell along: each has its second cell, and none of
# the old ones' is left.

require 'json'
require 'net/http'
require 'timeout'
require 'tmpdir'
require_relative 'gate_port'
require_relative 'gate_server'

ROOT = File.expand_path('../..', __dir__)
PORT = gate_port(Integer(ENV.fetch('BLIT_GATE_PORT', '19579'), 10))
BINARY = ENV.fetch('BLIT_GATE_BINARY', File.join(ROOT, 'build/blit/blit-server'))
BLUE = '#0000c8'

def check(ok, why)
  raise "WIDE_BACKGROUND_FAIL #{why}" unless ok
end

def request(method, path, body = nil)
  req = { 'GET' => Net::HTTP::Get, 'POST' => Net::HTTP::Post, 'PUT' => Net::HTTP::Put }.fetch(method).new(path)
  req['Content-Type'] = 'application/json'
  req.body = JSON.generate(body) if body
  response = Net::HTTP.start('127.0.0.1', PORT, read_timeout: 15) { |http| http.request(req) }
  [response.code.to_i, response.body]
end

def json(*args)
  code, body = request(*args)
  check(code.between?(200, 299), "#{args[0, 2].join(' ')} -> #{code}")
  JSON.parse(body)
end

# The colours in a cell's outermost column of pixels on its right.
def right_edge(bmp, cell_width, cell_height, column, row)
  offset = bmp[10, 4].unpack1('V')
  width = bmp[18, 4].unpack1('V')
  height = bmp[22, 4].unpack1('l<')
  bytes = bmp[28, 2].unpack1('v') / 8
  stride = (width * bytes + 3) / 4 * 4
  x = (column + 1) * cell_width - 1
  (row * cell_height...(row + 1) * cell_height).map do |y|
    line = height.positive? ? height - 1 - y : y
    format('#%02x%02x%02x', *bmp[offset + line * stride + x * bytes, 3].bytes.reverse)
  end
end

Dir.mktmpdir('blit-wide-background') do |work|
  env = gate_display_env.merge(
    'BLIT_PSF_FONT' => File.join(ROOT, 'assets/fonts/Blit-Terminus16.psf'),
    'BLIT_FONT_ROOT' => File.join(ROOT, 'assets/fonts'),
    'BLIT_LOGIN_AUTOSTART' => '0', 'BLIT_EXPECT_DESKTOP' => '0', 'BLIT_AUTH_TOKEN' => '',
    'BLIT_SETTINGS_PATH' => File.join(work, 'settings.json'))
  pid = gate_spawn(env, BINARY, PORT.to_s, out: File::NULL, err: File::NULL)
  begin
    Timeout.timeout(15) { sleep 0.1 until (request('GET', '/v1/version').first rescue nil) == 200 }
    blue = "\e[0;48;2;0;0;200m"
    rows = ["#{blue}A\u{1F389}B", "#{blue}A\u6F22B", "\e[0;7mA\u{1F389}B", "\e[0;7mA\u6F22B",
            "#{blue}A1\uFE0F\u20E3B"]
    text = File.join(work, 'text')
    over = "\e[8;2H\u6F22\u6F22\u6F22\u6F22\e[8;1H\u6F22\u6F22\e[9;1H\u6F22\u6F22\u6F22\u6F22\e[9;2H\u6F22\u6F22"
    File.write(text, "\e[2J\e[H\e[?25l#{over}\e[H#{rows.map { |row| "#{row}\e[0m\r\n" }.join}")
    session = json('POST', '/v1/terminal-sessions',
                   { command: '/bin/sh', display_id: 'display-1', arguments: ['-c', "cat #{text}; sleep 60"],
                     environment: {}, text_layout: 'emoji' })
    surface = "/v1/surfaces/#{session.fetch('surface_id')}/cells"
    cells = nil
    Timeout.timeout(10) do
      loop do
        cells = json('GET', surface).fetch('cells').to_h { |cell| [[cell['x'], cell['y']], cell] }
        break if cells.dig([3, rows.size - 1], 'text') == 'B'
        sleep 0.1
      end
    end
    rows.each_index do |y|
      owner, tail = cells[[1, y]], cells[[2, y]]
      check(owner['width'] == 2 && tail && tail['width'].zero?, "row #{y}: #{owner.inspect} is not two cells")
      %w[background foreground inverse].each do |key|
        check(owner.dig('style', key) == tail.dig('style', key),
              "row #{y}: #{key} #{owner.dig('style', key).inspect} beside #{tail.dig('style', key).inspect}")
      end
    end
    [7, 8].each do |y|
      widths = (0..9).map { |x| cells.dig([x, y], 'width') }
      widths.each_with_index do |width, x|
        check(widths[x + 1]&.zero?, "row #{y}: the wide character at #{x} has no second cell: #{widths}") if width == 2
        check(x.positive? && widths[x - 1] == 2, "row #{y}: half a character is left at #{x}: #{widths}") if width&.zero?
      end
    end
    sleep 0.5
    size = json('GET', '/v1/fonts').dig('active', 'cell_pixels')
    bmp = request('GET', '/v1/diagnostics/screenshots/display-1').last.b
    rows.each_index do |y|
      # The background as the letter A beside it shows it.
      plain = right_edge(bmp, size['width'], size['height'], 0, y).tally.max_by(&:last).first
      check(plain == BLUE, "row #{y}: the bar is #{plain}") if y < 2 || y == 4
      seen = right_edge(bmp, size['width'], size['height'], 2, y).tally
      check(seen.fetch(plain, 0) >= 2, "row #{y}: the right edge is #{seen.inspect}, not #{plain}")
    end
    revision = json('GET', surface).fetch('revision')
    code, body = request('PUT', surface, { base_revision: revision, cells: [{ x: 1, y: 10, text: "\u{1F389}",
                                                     style: { background: BLUE, foreground: '#ffffff', inverse: true } }] })
    check(code.between?(200, 299), "PUT cells -> #{code} #{body[0, 120]}")
    owner, tail = [1, 2].map { |x| json('GET', surface).fetch('cells').find { |c| c['x'] == x && c['y'] == 10 } }
    check(tail && owner['style'].values_at('background', 'foreground', 'inverse') ==
                  tail['style'].values_at('background', 'foreground', 'inverse'),
          "through the API: #{owner && owner['style'].inspect} beside #{tail && tail['style'].inspect}")
    puts "WIDE_BACKGROUND_PASS backend=#{GATE_BACKEND} rows=#{rows.size} halves=alike,whole pixels=bar"
  ensure
    Process.kill('TERM', pid) rescue nil
    Process.wait(pid) rescue nil
  end
end
