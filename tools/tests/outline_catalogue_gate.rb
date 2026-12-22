#!/usr/bin/env ruby
require 'json'
require 'tmpdir'
require_relative 'build_flags'
root = File.expand_path('../..', __dir__)
Dir.chdir(root) do
  manifest = JSON.parse(File.read('assets/fonts/fonts.source.json'))
  catalogue = JSON.parse(File.read(File.join('assets/fonts', manifest.fetch('catalogue').fetch('file'))))
  scalars = catalogue.values.grep(Hash).filter_map { |v| v['code'] }.map { |v| v.to_i(16) }.uniq.sort
  raise 'catalogue size changed' unless scalars.size == 10_386
  headers = BuildFlags.cflags('font')
  libraries = BuildFlags.libs('font')
  Dir.mktmpdir('blit-outline-catalogue') do |work|
    input = File.join(work, 'catalogue.txt')
    File.write(input, scalars.map { |v| v.to_s(16) }.join("\n"))
    binary = File.join(work, 'gate')
    raise 'compile failed' unless system('tcc', '-O2', '-std=c99', '-Wall', *headers,
      'tools/tests/outline_catalogue_gate.c', 'src/blit_font.c', 'src/blit_raster.c', *libraries, '-o', binary)
    # ADR 0195: every shipped text font, through the glyph stack.
    # ADR 0227: a directory in text/ is one font, of masters; it is opened
    # as one, and its rule picks the master for each size.
    fonts = manifest.fetch('text').map { |t| File.dirname(t.fetch('file')) == 'text' ? t.fetch('file') : File.dirname(t.fetch('file')) }.uniq
    # Two at a time, a process each (#231).
    fonts.each_slice(2) do |pair|
      runs = pair.map do |font|
        [font, Process.spawn(binary, 'assets/fonts/Blit-Terminus16.psf', "assets/fonts/#{font}",
                             'assets/fonts/NotoColorEmoji.ttf', input)]
      end
      failed = runs.reject { |_, pid| Process.wait2(pid).last.success? }.map(&:first)
      raise "raster catalogue failed: #{failed.join(', ')}" unless failed.empty?
    end
  end
end
