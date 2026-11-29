#!/usr/bin/env ruby
# frozen_string_literal: true

# Gitea #212 (ADR 0243 step 4): a cell's face, chosen per cell with ECMA-48
# FNT and SGR 10-19, end to end through the terminal and the API:
#
#   - /v1/fonts numbers every registry face, stable (the registry's), and
#     says which a cell may select;
#   - XTGETTCAP answers Fnt (a boolean) and Fnts (the selectable faces as
#     "<number>:<id>,...");
#   - FNT `CSI slot ; number SP D` binds a slot; SGR 11-19 give the cells
#     written after them that face (the cells API's style.face); SGR 10 and
#     SGR 0 go back to the primary; SGR 11-19 with the slot unbound change
#     nothing (programs written for the Linux console send SGR 11); an FNT
#     naming a face that is not selectable leaves the slot unbound; one
#     parameter is not FNT; RIS unbinds every slot; a blank cell has no face;
#   - a cells PUT may set a selectable face and is refused 400 for another;
#   - the screen draws a face's cell differently from the primary's.

require 'json'
require 'net/http'
require 'tmpdir'
require 'timeout'
require_relative 'gate_port'
require_relative 'gate_server'
require_relative 'gate_bmp'

ROOT = File.expand_path('../..', __dir__)
FONTS = File.join(ROOT, 'assets/fonts')
PORT = gate_port(Integer(ENV.fetch('BLIT_GATE_PORT', '19583'), 10))
TOKEN = 'cell-face-gate'
PROBE = File.join(ROOT, 'tools/tests/glyph_protocol_probe.rb')

$failures = 0
def check(condition, message)
  if condition
    puts "PASS #{message}"
  else
    $failures += 1
    warn "FAIL #{message}"
  end
  condition
end

def api(method, path, body = nil)
  klass = { 'GET' => Net::HTTP::Get, 'POST' => Net::HTTP::Post, 'PUT' => Net::HTTP::Put,
            'DELETE' => Net::HTTP::Delete }.fetch(method)
  request = klass.new(path, 'Authorization' => "Bearer #{TOKEN}", 'Content-Type' => 'application/json')
  request.body = JSON.generate(body) if body
  response = Net::HTTP.start('127.0.0.1', PORT, read_timeout: 20) { |h| h.request(request) }
  [response.code.to_i, (JSON.parse(response.body) rescue response.body)]
end

def wait_exit(id)
  Timeout.timeout(60) { sleep 0.05 while %w[starting running].include?(api('GET', "/v1/terminal-sessions/#{id}")[1]['state']) }
end

# What a program on the terminal is answered: one case per request.
def ask(requests)
  Dir.mktmpdir('blit-cell-face-q') do |work|
    input = File.join(work, 'cases.json')
    output = File.join(work, 'results.json')
    File.write(input, JSON.generate(requests.map { |r| { 'hex' => r.unpack1('H*'), 'timeout' => 5 } }))
    _, created = api('POST', '/v1/terminal-sessions', { 'command' => '/bin/sh',
                                                        'arguments' => ['-c', "ruby #{PROBE} #{input} #{output}; sleep 0.1"],
                                                        'environment' => {}, 'surface' => { 'width' => 80, 'height' => 24 } })
    wait_exit(created.fetch('id'))
    api('DELETE', "/v1/terminal-sessions/#{created['id']}")
    JSON.parse(File.read(output)).map { |r| [r['before'].to_s].pack('H*') }
  end
end

# A session that prints TEXT and stays: its row 0's cells, by column.
def cells_of(text)
  _, session = api('POST', '/v1/terminal-sessions',
                   { 'command' => '/bin/sh', 'display_id' => 'display-1',
                     'arguments' => ['-c', "printf '\\033[?25l\\033[2J\\033[H#{text}'; sleep 600"],
                     'surface' => { 'width' => 40, 'height' => 4 } })
  sleep 0.6
  _, cells = api('GET', "/v1/surfaces/#{session['surface_id']}/cells")
  [session, cells['cells'].select { |c| c['y'].zero? }.to_h { |c| [c['x'], c] }]
end

def face_of(cell)
  cell&.dig('style', 'face') || 0
end

Dir.mktmpdir('blit-cell-face') do |work|
  env = gate_display_env(width: 640, height: 384).merge(
    'BLIT_BIND_ADDRESS' => '127.0.0.1', 'BLIT_AUTH_TOKEN' => TOKEN, 'BLIT_LOGIN_AUTOSTART' => '0',
    'BLIT_EXPECT_DESKTOP' => '0', 'BLIT_FONT_ROOT' => FONTS, 'BLIT_FONT_LOCAL_ROOT' => File.join(work, 'local'),
    'BLIT_PSF_FONT' => File.join(FONTS, 'Blit-Terminus16.psf'), 'BLIT_SETTINGS_PATH' => File.join(work, 'settings.json'),
    'BLIT_GLYPH_STORE' => File.join(work, 'nostore'), 'BLIT_GLYPH_SYSTEM_DIRS' => ''
  )
  pid = gate_spawn(env, ENV.fetch('BLIT_GATE_BINARY', File.join(ROOT, 'build/blit/blit-server')), PORT.to_s,
                   out: File::NULL, err: File::NULL)
  begin
    Timeout.timeout(20) { sleep 0.1 until (api('GET', '/v1/version')[0] rescue nil) == 200 }

    # The numbers.
    registry = JSON.parse(File.read(File.join(FONTS, 'fonts.source.json')))
    declared = %w[text icons nerd symbols unifont colour text_emoji arabic_words pixel_fallback pixel_wide]
               .flat_map { |k| registry[k].is_a?(Array) ? registry[k] : [] }
    _, fonts = api('GET', '/v1/fonts')
    served = fonts['registry'].to_h { |f| [f['id'], [f['number'], f['selectable']]] }
    check(fonts['registry'].all? { |f| f['number'].is_a?(Integer) && f['number'].between?(1, 127) } &&
          fonts['registry'].map { |f| f['number'] }.uniq.size == fonts['registry'].size,
          "every registry face has its own number, 1-127 (#{fonts['registry'].size})")
    selectable = fonts['registry'].select { |f| f['selectable'] }.map { |f| f['id'] }.sort
    check(selectable == %w[fira-code hack ibm-3270 ibm-plex-mono jetbrains-mono-nl noto-sans-math noto-sans-symbols
                           noto-sans-symbols-2].sort,
          "the selectable faces are the outline text faces and the symbol faces (#{selectable})")
    plex = served['ibm-plex-mono'][0]
    math = served['noto-sans-math'][0]
    nerd = served['symbols-nerd-font-mono'][0]

    # XTGETTCAP.
    fnt, fnts, other = ask(["\eP+q#{'Fnt'.unpack1('H*')}\e\\", "\eP+q#{'Fnts'.unpack1('H*')}\e\\",
                            "\eP+q#{'Fntx'.unpack1('H*')}\e\\"])
    want_list = fonts['registry'].select { |f| f['selectable'] }.sort_by { |f| f['number'] }
                                 .map { |f| "#{f['number']}:#{f['id']}" }.join(',')
    check(fnt == "\eP1+r#{'Fnt'.unpack1('H*').upcase}\e\\", "XTGETTCAP Fnt is answered present (#{fnt.inspect})")
    check(fnts == "\eP1+r#{'Fnts'.unpack1('H*').upcase}=#{want_list.unpack1('H*').upcase}\e\\",
          "XTGETTCAP Fnts is the selectable faces, #{want_list}")
    check(other.start_with?("\eP0+r"), 'an unknown name next to them is still refused')

    # FNT and SGR 10-19, through the cells.
    session, row = cells_of("A\\033[2;#{plex} D\\033[12mB\\033[0mC\\033[12mD\\033[10mE")
    check(face_of(row[0]).zero? && face_of(row[1]) == plex && face_of(row[2]).zero? &&
          face_of(row[3]) == plex && face_of(row[4]).zero?,
          "FNT binds slot 2 to IBM Plex Mono (#{plex}); SGR 12 gives the next cells that face; SGR 0 and SGR 10 end it " \
          "(#{(0..4).map { |x| face_of(row[x]) }})")
    api('DELETE', "/v1/terminal-sessions/#{session['id']}")
    session, row = cells_of("\\033[11mA\\033[3;#{nerd} D\\033[13mB\\033[4 DC\\033[14mD")
    check((0..3).all? { |x| face_of(row[x]).zero? },
          'SGR 11 with the slot unbound changes nothing; FNT naming a face that is not selectable (Nerd) leaves its ' \
          "slot unbound; one parameter is not FNT (#{(0..3).map { |x| face_of(row[x]) }})")
    api('DELETE', "/v1/terminal-sessions/#{session['id']}")
    # DECSTR keeps the screen: the cell before it shows the binding worked.
    session, row = cells_of("\\033[5;#{math} D\\033[15mA\\033[!p\\033[15mB")
    check(row[0]&.fetch('text') == 'A' && face_of(row[0]) == math && row[1]&.fetch('text') == 'B' && face_of(row[1]).zero?,
          "DECSTR unbinds every slot: A in Noto Sans Math (#{face_of(row[0])}), SGR 15 after it changes nothing " \
          "(#{face_of(row[1])})")
    api('DELETE', "/v1/terminal-sessions/#{session['id']}")
    # RIS clears the screen too: the cell after it is the only witness.
    session, row = cells_of("\\033[5;#{math} D\\033c\\033[15mB")
    check(row[0]&.fetch('text') == 'B' && face_of(row[0]).zero?,
          "RIS unbinds every slot: SGR 15 after it changes nothing (#{face_of(row[0])})")
    api('DELETE', "/v1/terminal-sessions/#{session['id']}")
    session, row = cells_of("\\033[6;#{plex} D\\033[16mAB\\033[2K")
    check(row.values.none? { |c| face_of(c) != 0 }, 'an erased line keeps no face')
    api('DELETE', "/v1/terminal-sessions/#{session['id']}")

    # A cells PUT.
    _, session = api('POST', '/v1/terminal-sessions', { 'command' => '/bin/cat', 'surface' => { 'width' => 10, 'height' => 2 } })
    sid = session['surface_id']
    _, state = api('GET', "/v1/surfaces/#{sid}/cells")
    code, = api('PUT', "/v1/surfaces/#{sid}/cells",
                { base_revision: state['revision'], cells: [{ x: 0, y: 0, text: 'Q', style: { face: plex } }] })
    _, after = api('GET', "/v1/surfaces/#{sid}/cells")
    q = after['cells'].find { |c| c['x'].zero? && c['y'].zero? }
    code_bad, problem = api('PUT', "/v1/surfaces/#{sid}/cells",
                            { base_revision: after['revision'], cells: [{ x: 1, y: 0, text: 'R', style: { face: nerd } }] })
    check(code == 200 && face_of(q) == plex && code_bad == 400,
          "a cells PUT sets a selectable face (#{code}, #{face_of(q)}) and is refused another (#{code_bad} " \
          "#{problem.is_a?(Hash) ? problem['code'] : problem})")
    api('DELETE', "/v1/terminal-sessions/#{session['id']}")

    # Drawn: the same letter in two faces is two pictures.
    session, = cells_of("AA\\033[2;#{plex} D\\033[12mA")
    sleep 0.6
    image = Socket.tcp('127.0.0.1', PORT) do |s|
      s.write("GET /v1/diagnostics/screenshots/display-1 HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer #{TOKEN}\r\n" \
              "Connection: close\r\n\r\n")
      GateBmp.new(s.read.split("\r\n\r\n", 2)[1])
    end
    grid = api('GET', '/v1/topology')[1]['panes'][0]['cell_grid']
    pick = lambda do |column|
      cw = grid['cell_width']
      ch = grid['cell_height']
      (0...ch).flat_map { |y| (0...cw).map { |x| image.pixel(grid['origin_x'] + column * cw + x, grid['origin_y'] + y).max } }
    end
    check(pick.call(0) == pick.call(1) && pick.call(1) != pick.call(2),
          'the screen draws the face\'s A differently from the primary\'s, and two primary A\'s alike')
    api('DELETE', "/v1/terminal-sessions/#{session['id']}")
  ensure
    Process.kill('TERM', pid) rescue nil
    Process.wait(pid) rescue nil
  end
end

if $failures.zero?
  puts 'CELL_FACE_GATE_PASS numbers=stable selectable=8 xtgettcap=Fnt+Fnts fnt=slot sgr=11-19+10+0 unbound=no_change ' \
       'not_selectable=unbound one_parameter=not_fnt decstr+ris=unbind erase=no_face put=validated drawn=differs'
else
  warn "CELL_FACE_GATE_FAIL #{$failures} checks failed"
  exit 1
end
