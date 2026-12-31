#!/usr/bin/env ruby
# frozen_string_literal: true

# ADR 0181 step 2. The GLES compositor inside native KMS:
#   1. gles_frame_gate.c: a frame drawn by GLES (surfaceless) reads back
#      byte for byte, at 1024x768, 1920x2160 and a padded pitch.
#   2. Surfaceless test mode: the output reports `gles` with its renderer and
#      counts frames drawn through it; a screenshot is served.
#   3. GBM requested where there is none (the DRM mock is a plain file): the
#      output falls back to `cpu`, says why, and keeps presenting.
#   4. server.kms_compositor is validated, saved, and applied at the next start.
#   5. A GLES start that never became healthy is not repeated on the next start.
# Every other gate runs through GLES with BLIT_GATE_BACKEND=gles.

require 'json'
require 'fileutils'
require 'net/http'
require 'timeout'
require 'tmpdir'
require_relative 'gate_port'
require_relative 'gate_server'
require_relative 'build_flags'

frame = File.join(Dir.tmpdir, "blit-gles-frame-#{Process.pid}")
at_exit { File.delete(frame) if File.exist?(frame) }
abort 'GLES_COMPOSITOR_FAIL gles_frame_gate does not compile' unless
  system('tcc', '-O2', '-std=c99', *BuildFlags.cflags('gles'),
         File.join(GATE_ROOT, 'tools/tests/gles_frame_gate.c'),
         File.join(GATE_ROOT, 'src/blit_gles.c'), '-o', frame)
frame_line = `#{frame} 2>&1`.strip
abort "GLES_COMPOSITOR_FAIL #{frame_line}" unless $?.success?

def server(port, env)
  pid = gate_spawn(env.merge('BLIT_LOGIN_AUTOSTART' => '0',
                        'BLIT_PSF_FONT' => File.join(GATE_ROOT, 'assets/fonts/Blit-Terminus16.psf')),
              ENV.fetch('BLIT_GATE_BINARY', File.join(GATE_ROOT, 'build/blit/blit-server')),
              port.to_s, out: File::NULL, err: File::NULL)
  base = URI("http://127.0.0.1:#{port}")
  Timeout.timeout(15) do
    loop do
      begin
        break if Net::HTTP.get_response(base + '/v1/version').code == '200'
      rescue StandardError
        nil
      end
      sleep 0.1
    end
  end
  yield base
ensure
  Process.kill('TERM', pid) rescue nil
  Process.wait(pid) rescue nil
end

def compositor(base)
  JSON.parse(Net::HTTP.get(base + '/v1/diagnostics')).dig('render', 'outputs', 0, 'compositor')
end

def screenshot_ok(base)
  response = Net::HTTP.get_response(base + '/v1/diagnostics/screenshots/display-1')
  response.code == '200' && response.body.start_with?('BM')
end

port = gate_port(Integer(ENV.fetch('BLIT_GLES_COMPOSITOR_PORT', '19613')))
server(port, gate_display_env(backend: 'gles')) do |base|
  first = compositor(base)
  abort "GLES_COMPOSITOR_FAIL surfaceless output is not on GLES: #{first.inspect}" unless
    first['active'] == 'gles' && first['requested'] == 'gles' && !first['renderer'].empty?
  abort 'GLES_COMPOSITOR_FAIL no screenshot from the GLES output' unless screenshot_ok(base)
  Net::HTTP.post(base + '/v1/input/inject', JSON.generate(kind: 'pointer_motion', x: 300, y: 200),
                 'Content-Type' => 'application/json')
  sleep 0.5
  after = compositor(base)
  drawn = ->(c) { c['gles_frames'] + c.fetch('gpu_composed_frames', 0) }
  abort "GLES_COMPOSITOR_FAIL frames are not drawn through GLES: #{after.inspect}" unless
    drawn.call(after) > drawn.call(first)
  abort "GLES_COMPOSITOR_FAIL the GPU did not compose: #{after.inspect}" unless
    after['gpu_composed_frames'].to_i.positive?
end

gbm = gate_display_env(backend: 'gles').merge('BLIT_GLES_PLATFORM' => nil)
server(port, gbm) do |base|
  state = compositor(base)
  abort "GLES_COMPOSITOR_FAIL a failed GBM start did not fall back: #{state.inspect}" unless
    state['active'] == 'cpu' && state['requested'] == 'gles' && state['reason'].include?('gbm')
  abort 'GLES_COMPOSITOR_FAIL no screenshot after the fallback' unless screenshot_ok(base)
end

# 4. The saved setting selects it at the next start, as the API is the only
#    way to configure a host: server.kms_compositor (cpu|gles).
Dir.mktmpdir('blit-gles-setting') do |root|
  env = gate_display_env(backend: 'native').merge(
    'BLIT_GLES_PLATFORM' => 'surfaceless', 'BLIT_SETTINGS_PATH' => File.join(root, 'settings.json'))
  put = lambda do |base, document, revision|
    request = Net::HTTP::Put.new(base + '/v1/settings')
    request['Content-Type'] = 'application/json'
    request['If-Match'] = revision.to_s
    request.body = JSON.generate(document: document)
    Net::HTTP.start(base.host, base.port) { |http| http.request(request) }.code
  end
  server(port, env) do |base|
    abort 'GLES_COMPOSITOR_FAIL default is not cpu' unless compositor(base)['active'] == 'cpu'
    settings = JSON.parse(Net::HTTP.get(base + '/v1/settings'))
    server_settings = settings['document'].fetch('server', {})
    code = put.call(base, settings['document'].merge('server' => server_settings.merge('kms_compositor' => 'opengl')),
                    settings['revision'])
    abort "GLES_COMPOSITOR_FAIL an invalid compositor was accepted: #{code}" unless code == '400'
    code = put.call(base, settings['document'].merge('server' => server_settings.merge('kms_compositor' => 'gles')),
                    settings['revision'])
    abort "GLES_COMPOSITOR_FAIL saving gles failed: #{code}" unless code == '200'
  end
  server(port, env) do |base|
    effective = JSON.parse(Net::HTTP.get(base + '/v1/settings')).dig('effective', 'kms_compositor')
    state = compositor(base)
    abort "GLES_COMPOSITOR_FAIL the saved compositor did not apply: #{effective} #{state.inspect}" unless
      effective == 'gles' && state['active'] == 'gles'
  end

  # 5. The start guard. A marker left by a GLES start that never became
  #    healthy (a crash) makes the next start use CPU, saying why, and is
  #    cleared so a deliberate restart tries GLES again. A healthy start
  #    removes its own marker once every GLES output has drawn and flipped.
  marker = File.join(root, 'settings.json.gles-starting')
  File.write(marker, '')
  server(port, env) do |base|
    state = compositor(base)
    abort "GLES_COMPOSITOR_FAIL a crashed GLES start was retried: #{state.inspect}" unless
      state['active'] == 'cpu' && state['requested'] == 'gles' &&
      state['reason'].include?('previous GLES start')
    abort 'GLES_COMPOSITOR_FAIL the guard marker was not cleared' if File.exist?(marker)
  end
  # A start stopped in order inside the hold (an update, a restart) is not a
  # crash: it removes its marker, and the next start still gets GLES.
  server(port, env) do |base|
    abort 'GLES_COMPOSITOR_FAIL a GLES start left no marker' unless File.exist?(marker)
  end
  abort 'GLES_COMPOSITOR_FAIL an orderly stop left the guard marker' if File.exist?(marker)
  server(port, env) do |base|
    state = compositor(base)
    abort "GLES_COMPOSITOR_FAIL an orderly stop cost the next start GLES: #{state.inspect}" unless
      state['active'] == 'gles'
  end
  # Six seconds, not one: the marker is to be seen before they are over.
  server(port, env.merge('BLIT_GLES_GUARD_SECONDS' => '6')) do |base|
    abort 'GLES_COMPOSITOR_FAIL a GLES start left no marker' unless File.exist?(marker)
    abort 'GLES_COMPOSITOR_FAIL GLES did not start after the guard' unless compositor(base)['active'] == 'gles'
    Timeout.timeout(30) do
      until !File.exist?(marker)
        Net::HTTP.post(base + '/v1/input/inject',
                       JSON.generate(kind: 'pointer_motion', x: 100 + rand(200), y: 100),
                       'Content-Type' => 'application/json')
        sleep 0.2
      end
    end
  end

  # 6. A GPU start that hangs rather than crashes (issue #109). The API does
  #    not come up behind it; on the host the console watchdog kills the
  #    server after 10 s and systemd starts it again. The guard marker must
  #    already be on disk while it hangs, so that next start is on the CPU
  #    and the API answers; the one after tries the GPU again.
  FileUtils.rm_f(marker)
  hung = gate_spawn(env.merge('BLIT_LOGIN_AUTOSTART' => '0', 'BLIT_TEST_MODE' => '1',
                         'BLIT_TEST_GLES_HANG_MS' => '60000',
                         'BLIT_PSF_FONT' => File.join(GATE_ROOT, 'assets/fonts/Blit-Terminus16.psf')),
               ENV.fetch('BLIT_GATE_BINARY', File.join(GATE_ROOT, 'build/blit/blit-server')),
               port.to_s, out: '/dev/null', err: '/dev/null')
  begin
    Timeout.timeout(10) { sleep 0.1 until File.exist?(marker) }
    sleep 1.5
    reachable = begin
      Net::HTTP.start('127.0.0.1', port, open_timeout: 1, read_timeout: 1) { |h| h.get('/v1/version') }
      true
    rescue StandardError
      false
    end
    abort 'GLES_COMPOSITOR_FAIL a hung GPU start is reachable; the test hook did not hang it' if reachable
  ensure
    Process.kill('KILL', hung) rescue nil
    Process.wait(hung) rescue nil
  end
  abort 'GLES_COMPOSITOR_FAIL a hung GPU start left no guard marker' unless File.exist?(marker)
  server(port, env) do |base|
    state = compositor(base)
    abort "GLES_COMPOSITOR_FAIL the start after a hung GPU start was not on the CPU: #{state.inspect}" unless
      state['active'] == 'cpu' && state['reason'].include?('previous GLES start')
  end
  server(port, env) do |base|
    abort 'GLES_COMPOSITOR_FAIL the GPU was not tried again after the hang' unless compositor(base)['active'] == 'gles'
  end

  # 7, 8. A start that hangs outside the GPU start (Gitea #162): opening the
  #    display device, or setting up the outputs. The phase is on disk while
  #    it hangs; the next start serves the API with no displays and says why
  #    (the box stays reachable); the one after starts the displays, and a
  #    healthy start removes the marker.
  display_marker = File.join(root, 'settings.json.display-starting')
  { 'BLIT_TEST_DRM_HANG_MS' => ['drm', 'opening the display device'],
    'BLIT_TEST_OUTPUTS_HANG_MS' => ['outputs', 'setting up the outputs'] }.each do |hook, (phase, said)|
    FileUtils.rm_f([marker, display_marker])
    hung = gate_spawn(env.merge('BLIT_LOGIN_AUTOSTART' => '0', 'BLIT_TEST_MODE' => '1', hook => '60000',
                                'BLIT_PSF_FONT' => File.join(GATE_ROOT, 'assets/fonts/Blit-Terminus16.psf')),
                      ENV.fetch('BLIT_GATE_BINARY', File.join(GATE_ROOT, 'build/blit/blit-server')),
                      port.to_s, out: '/dev/null', err: '/dev/null')
    begin
      Timeout.timeout(10) { sleep 0.1 until File.exist?(display_marker) && File.read(display_marker) == phase }
      sleep 1.5
      reachable = begin
        Net::HTTP.start('127.0.0.1', port, open_timeout: 1, read_timeout: 1) { |h| h.get('/v1/version') }
        true
      rescue StandardError
        false
      end
      abort "GLES_COMPOSITOR_FAIL a start hung in #{phase} is reachable; the test hook did not hang it" if reachable
    rescue Timeout::Error
      abort "GLES_COMPOSITOR_FAIL a start hung in #{phase} left no marker saying so: " \
            "#{File.exist?(display_marker) ? File.read(display_marker).inspect : 'none'}"
    ensure
      Process.kill('KILL', hung) rescue nil
      Process.wait(hung) rescue nil
    end
    server(port, env) do |base|
      backend = JSON.parse(Net::HTTP.get(base + '/v1/server')).fetch('display_backend')
      abort "GLES_COMPOSITOR_FAIL the start after a #{phase} hang was not API-only with its reason: #{backend.inspect}" unless
        backend['ready'] == false && backend['error'].include?("the previous start hung while #{said}")
      abort "GLES_COMPOSITOR_FAIL the #{phase} marker was not cleared" if File.exist?(display_marker)
    end
    server(port, env) do |base|
      backend = JSON.parse(Net::HTTP.get(base + '/v1/server')).fetch('display_backend')
      abort "GLES_COMPOSITOR_FAIL the displays were not started again after a #{phase} hang: #{backend.inspect}" unless
        backend['ready'] == true
      Timeout.timeout(10) { sleep 0.1 while File.exist?(display_marker) }
    rescue Timeout::Error
      abort "GLES_COMPOSITOR_FAIL a healthy start left its display marker"
    end
  end

  # 9. Stopped in order while its displays were still starting (held here
  #    by a test hook: no flip yet, or a display that never flips): not a
  #    hang -- no marker left, and the next start has its displays.
  FileUtils.rm_f([marker, display_marker])
  server(port, env.merge('BLIT_TEST_MODE' => '1', 'BLIT_TEST_DISPLAY_GUARD_HOLD' => '1')) do |_base|
    abort 'GLES_COMPOSITOR_FAIL no display marker while the displays were starting' unless
      File.exist?(display_marker) && File.read(display_marker) == 'outputs'
  end
  abort 'GLES_COMPOSITOR_FAIL an orderly stop left the display marker' if File.exist?(display_marker)
  server(port, env) do |base|
    backend = JSON.parse(Net::HTTP.get(base + '/v1/server')).fetch('display_backend')
    abort "GLES_COMPOSITOR_FAIL the start after an orderly stop had no displays: #{backend.inspect}" unless
      backend['ready'] == true
  end
end

puts "GLES_COMPOSITOR_PASS #{frame_line.sub('GLES_FRAME_PASS ', 'frame=')} " \
     'surfaceless=gles fallback=cpu_with_reason setting=saved_and_applied guard=crash_start_skipped_then_retried ' \
     'orderly_stop=not_a_crash hung_start=cpu_next_then_gpu hung_drm=api_only_next_then_displays ' \
     'hung_outputs=api_only_next_then_displays healthy=marker_cleared orderly_stop_while_starting=displays_next'
