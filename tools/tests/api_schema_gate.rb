#!/usr/bin/env ruby
# frozen_string_literal: true

# Keep the machine-readable contract aligned with the implemented gateway
# routes. The OpenAPI document is authoritative; this gate only checks the
# routing invariants that a generic YAML parser can verify without generated
# bindings.

require 'yaml'

schema_path = ARGV.fetch(0, 'openapi/blit-0.1.yaml')
schema = YAML.load_file(schema_path)
raise 'schema is not OpenAPI 3.1' unless schema.fetch('openapi') == '3.1.0'

paths = schema.fetch('paths')
keyboard=schema.dig('components','schemas','TerminalCapabilities','properties','keyboard')
raise 'Kitty keyboard capability contract drift' unless keyboard &&
  keyboard.dig('properties','supported_flags','const')==31 &&
  keyboard.dig('properties','stack_depth','maximum')==16
pixel_begin=schema.dig('components','schemas','StreamPixelFrameBegin')
%w[placement_width placement_height].each do |key|
  prop=pixel_begin.fetch('properties').fetch(key)
  raise 'pixel destination range drift' unless prop.values_at('type','minimum','maximum')==['integer',1,65535]
  other=key=='placement_width' ? 'placement_height' : 'placement_width'
  raise 'pixel destination dimensions must be paired' unless pixel_begin.dig('dependentRequired',key)==[other]
end
# Every client message the stream dispatcher recognises by its type has a
# schema in x-blit-stream. pixel_frame_end and pixel_frame_hide were accepted
# for releases with none.
stream_types = schema.dig('paths','/v1/stream','get','x-blit-stream','messages').filter_map do |message|
  ref = message['$ref'] or next
  schema.dig('components','schemas',ref.split('/').last,'properties','type','const')
end
# The dispatcher reads the message's own `type` member (security review
# SR-20) and compares it by name.
parsed_types = File.read(File.join(__dir__,'../../src/blit_stream.h'))
  .scan(/strcmp\(type, "([a-z_]+)"\) == 0/).flatten.uniq
raise 'the stream dispatcher parses no typed message: this check is stale' if parsed_types.empty?
missing_types = parsed_types - stream_types
raise "stream messages without a schema in x-blit-stream: #{missing_types.join(', ')}" unless missing_types.empty?
# The server's one route table and this document are the same list (#227), and
# a route takes a query string exactly where the document gives it one.
table = File.read(File.join(__dir__,'../../src/blit_routes.h'))[/static const BlitRoute blit_routes\[\] = \{\n(.*?)^\};/m, 1]
raise 'blit_routes[] not found: this check is stale' unless table
served = table.scan(/^\s*\{"([A-Z*]+)", "([^"]+)", (\w+),/).reject { |method, path, _| method == '*' || path.end_with?('{...}') }
documented = paths.flat_map do |path, item|
  %w[get put post patch delete].select { |method| item[method] }.map do |method|
    operation = item[method]
    parameters = (item['parameters'] || []) + (operation['parameters'] || [])
    parameters = parameters.map do |x|
      next x unless x['$ref']
      schema.dig(*x['$ref'].split('/').drop(1)) or raise "#{method} #{path}: #{x['$ref']} is not defined"
    end
    # ADR 0249: a call the look-only key opens is marked in both.
    [method.upcase, path, parameters.any? { |x| x['in'] == 'query' } ? 'ROUTE_QUERY' :
                          operation['x-look-only-key'] ? 'ROUTE_LOOK' : '0']
  end
end
raise "a route twice in blit_routes[]: #{served.map { |r| r[0, 2] }.tally.select { |_, n| n > 1 }.keys}" unless
  served.map { |r| r[0, 2] }.uniq.size == served.size
raise "routes served and not documented as such: #{(served - documented).inspect}" unless (served - documented).empty?
raise "routes documented and not served as such: #{(documented - served).inspect}" unless (documented - served).empty?
font_configuration = schema.dig('components','schemas','FontConfiguration')
raise 'font size controls must be exclusive' unless
  font_configuration.dig('not','required') == %w[scale size_px]
pixel_size = font_configuration.dig('properties','size_px')
raise 'pixel font size must be an integer 8..64' unless
  pixel_size['type'] == 'integer' && pixel_size['minimum'] == 8 && pixel_size['maximum'] == 64
font_active = schema.dig('components','schemas','FontProfiles','properties','active')
raise 'font size policy observation missing' unless
  %w[sizing size_px cell_pixels].all? { |key| font_active.fetch('required').include?(key) } &&
  font_active.dig('properties','sizing','enum') == %w[scale pixels]
raise "unexpected path count #{paths.length}" unless paths.length == 64
# ADR 0233: the Arabizi engine's dry run.
raise 'arabizi convert contract missing' unless
  paths.dig('/v1/input/arabizi/convert','post','operationId') == 'convertArabizi' &&
  paths.dig('/v1/input/arabizi/convert','post','requestBody','content','application/json','schema','required') == %w[text]
# ADR 0231 step 2: the keyboards, their current one, what the system has.
raise 'input keyboards contract missing' unless
  paths.dig('/v1/input/keyboards','get','operationId') == 'getInputKeyboards' &&
  paths.dig('/v1/input/keyboards','put','operationId') == 'putInputKeyboards' &&
  paths.dig('/v1/input/keyboards/available','get','operationId') == 'getAvailableKeyboards' &&
  schema.dig('components','schemas','Keyboards','required') == %w[keyboards current]
# ADR 0228: the keyboard as an xkb keymap, text, with its ETag.
raise 'input keymap contract missing' unless
  paths.dig('/v1/input/keymap','get','operationId') == 'getInputKeymap' &&
  paths.dig('/v1/input/keymap','get','responses','200','content').key?('text/plain') &&
  paths.dig('/v1/input/keymap','get','responses','200','headers').key?('ETag')
raise 'font icon discovery contract missing' unless
  paths.dig('/v1/fonts/icons','get','operationId') == 'getFontIconCatalogue' &&
  schema.dig('components','schemas','FontIconCatalogue','required').sort ==
    %w[revision version profiles columns namespace license icons text_glyphs retired cell_geometry].sort &&
  schema.dig('components','schemas','FontIcon','properties','signal_level','maximum') == 4
# ADR 0243 step 3: glyph sets by set and name -- the listing, a page, a
# lookup; the address grammar as the draft writes it; 128 a page; retired
# is its own answer; GET /v1/fonts reports the sets.
glyph_schemas = schema.dig('components','schemas')
raise 'glyph sets contract missing' unless
  paths.dig('/v1/fonts/sets','get','operationId') == 'listGlyphSets' &&
  paths.dig('/v1/fonts/sets/{set_id}','get','operationId') == 'listGlyphSetNames' &&
  paths.dig('/v1/fonts/sets/{set_id}/{name}','get','operationId') == 'lookUpGlyphName' &&
  paths.dig('/v1/fonts/sets/{set_id}/{name}','get','responses','410','content','application/problem+json','schema','$ref') ==
    '#/components/schemas/GlyphNameRetired' &&
  glyph_schemas.dig('GlyphSetId','pattern') == '^[a-z][a-z0-9]*(-[a-z0-9]+)*$' && glyph_schemas.dig('GlyphSetId','maxLength') == 32 &&
  glyph_schemas.dig('GlyphName','pattern') == '^[a-z0-9][a-z0-9_-]*$' && glyph_schemas.dig('GlyphName','maxLength') == 96 &&
  glyph_schemas.dig('GlyphSetPage','properties','names','maxItems') == 128 &&
  paths.dig('/v1/fonts/sets/{set_id}','get','parameters').any? { |p| p['name'] == 'limit' && p.dig('schema','maximum') == 128 } &&
  glyph_schemas.dig('GlyphSet','required') == %w[id owner scope version count faces source] &&
  glyph_schemas.dig('GlyphSet','properties','scope','enum') == %w[portable terminal-local] &&
  glyph_schemas.dig('FontProfiles','required').include?('sets')
# ADR 0245 phase 2a: installed sets -- import and removal in the system
# scope, the store's report, a set's source and install.
raise 'installed glyph sets contract missing' unless
  paths.dig('/v1/fonts/glyphs','get','operationId') == 'getGlyphStore' &&
  paths.dig('/v1/fonts/glyphs/system/{set_id}','put','operationId') == 'importGlyphSet' &&
  paths.dig('/v1/fonts/glyphs/system/{set_id}','delete','operationId') == 'removeGlyphSet' &&
  paths.dig('/v1/fonts/glyphs/system/{set_id}/licence','get','operationId') == 'getGlyphSetLicence' &&
  paths.dig('/v1/fonts/glyphs/system/{set_id}','put','parameters').any? { |p| p['name'] == 'X-Blit-Glyph-Parts' } &&
  glyph_schemas.dig('GlyphSet','properties','owner','enum') == %w[blit emoji nerd x] &&
  glyph_schemas.dig('GlyphSet','properties','source','enum') == %w[shipped installed] &&
  glyph_schemas.dig('GlyphInstall','properties','state','enum') == %w[loaded refused] &&
  glyph_schemas.dig('InstalledGlyphSetId','pattern') == '^x-[a-z0-9]+(-[a-z0-9]+)*$' &&
  # Gitea #216: the import runs off the loop; the answer says what it held,
  # and a removal meanwhile is 409.
  (glyph_schemas.dig('GlyphImport','required') & %w[import_us loop_us]).size == 2 &&
  paths.dig('/v1/fonts/glyphs/system/{set_id}','delete','responses').key?('409')
# ADR 0245 phase 2b: a uid's scope (signed only: its parts header has the
# manifest and signature), the views the set routes answer in, the quota.
raise 'user-scope glyph sets contract missing' unless
  paths.dig('/v1/fonts/glyphs/users/{uid}/{set_id}','put','operationId') == 'importUserGlyphSet' &&
  paths.dig('/v1/fonts/glyphs/users/{uid}/{set_id}','delete','operationId') == 'removeUserGlyphSet' &&
  paths.dig('/v1/fonts/glyphs/users/{uid}/{set_id}/licence','get','operationId') == 'getUserGlyphSetLicence' &&
  paths.dig('/v1/fonts/glyphs/users/{uid}/{set_id}','put','responses').key?('403') &&
  paths.dig('/v1/fonts/glyphs/users/{uid}/{set_id}','put','parameters')
    .find { |p| p['name'] == 'X-Blit-Glyph-Parts' }.dig('schema','pattern').start_with?('^manifest=') &&
  %w[/v1/fonts/sets /v1/fonts/sets/{set_id} /v1/fonts/sets/{set_id}/{name}].all? do |route|
    paths.dig(route,'get','parameters').any? { |p| p['$ref'] == '#/components/parameters/GlyphViewSession' }
  end &&
  glyph_schemas.dig('GlyphInstall','properties','scope','enum') == %w[system user] &&
  glyph_schemas.dig('GlyphInstall','properties').key?('uid') &&
  glyph_schemas.dig('GlyphImport','properties','scope','enum') == %w[system user] &&
  glyph_schemas.dig('GlyphStore','properties','ledger','required').include?('users') &&
  # Phase 2c: the system sources' rescan, how each set came.
  paths.dig('/v1/fonts/glyphs/rescan','post','operationId') == 'rescanGlyphSources' &&
  glyph_schemas.dig('GlyphInstall','properties','via','enum') == %w[http frame dir] &&
  glyph_schemas.dig('GlyphInstall','properties').key?('source')
# ADR 0212: a catalogue a client can map dynamically -- every cell_geometry
# entry typed with what it is and which pens to set, a revision, an ETag and
# a conditional request.
glyph = schema.dig('components','schemas','CellGeometryGlyph')
raise 'cell_geometry entries are not typed' unless
  glyph.fetch('required').sort == %w[id codepoint colour shape part cells background foreground line].sort &&
  glyph.fetch('additionalProperties') == false &&
  glyph.dig('properties','part','enum') ==
    %w[bar-corner title-bar note-close frame dialog-border button-cap checkbox switch capsule
       lcd-big-top lcd-big-bottom lcd-digit lcd-colon led slider fader key scrollbar] &&
  glyph.dig('properties','background','enum') == %w[bar panel wallpaper dialog-face button-face] &&
  glyph.dig('properties','foreground','enum') == %w[ink track bar] &&
  glyph.dig('properties','line','enum') == %w[none highlight box-face dialog-face button-face knob shade] &&
  glyph.dig('properties','cells','required').sort == %w[position span]
# ADR 0214: the outer-edge frame's set, and a deprecation a client can read.
raise 'the frame set or the deprecation of a replaced glyph is not typed' unless
  glyph.dig('properties','set','enum').include?('frame') &&
  glyph.dig('properties','deprecated','type') == 'boolean' && glyph.dig('properties','deprecated','const') == true &&
  glyph.dig('properties','replaced_by','type') == 'array' && glyph.dig('properties','replaced_by','items','type') == 'string' &&
  glyph.dig('properties','replaced_by','minItems') == 1 && !glyph.fetch('required').include?('deprecated')
# 0.3.54: an icon can be deprecated the same way (wifi-1..4 -> cellular-1..4).
icon = schema.dig('components','schemas','FontIcon')
raise 'the deprecation of a renamed icon is not typed' unless
  icon.dig('properties','deprecated','const') == true && icon.dig('properties','replaced_by','items','type') == 'string' &&
  icon.dig('properties','replaced_by','minItems') == 1 && !icon.fetch('required').include?('deprecated')
raise 'docs/api.md does not describe deprecated and replaced_by' unless
  File.read(File.expand_path('../../docs/api.md', __dir__)).then { |t| t.include?('`deprecated: true`') && t.include?('`replaced_by`') }
icons_get = paths.dig('/v1/fonts/icons','get')
raise 'the catalogue has no revision, ETag or conditional request' unless
  schema.dig('components','schemas','FontIconCatalogue','properties','revision','pattern') == '^[0-9a-f]{64}$' &&
  icons_get.fetch('parameters').any? { |p| p['name'] == 'If-None-Match' && p['in'] == 'header' } &&
  icons_get.dig('responses','200','headers','ETag') && icons_get.dig('responses','304','headers','ETag')
capabilities = schema.dig('components','schemas','ServerDetails','properties','capabilities','description').to_s
raise 'the SGR capability flags are not documented' unless %w[sgr-framed sgr-framed-bar sgr-shadow].all? { |f| capabilities.include?(f) }
console=schema.dig('components','schemas','ConsoleDiagnostics')
raise 'native console observation contract missing' unless
  paths.dig('/v1/diagnostics/console','get','operationId') == 'getConsoleDiagnostics' &&
  console['additionalProperties'] == false &&
  console.dig('properties','evdev_exclusive','enum') == [false] &&
  console.dig('properties','owner','enum') == %w[native unmanaged]

settings = schema.fetch('components').fetch('schemas').fetch('Settings')
provenance = settings.dig('properties','effective','properties','presentation_configuration')
raise 'presentation provenance contract missing' unless provenance &&
  provenance['additionalProperties'] == false &&
  provenance['required'].sort == %w[backend_source backend_environment
    backend_environment_valid configuration_valid].sort &&
  provenance.dig('properties','backend_source','enum') == %w[saved-settings environment default]
appearance = schema.fetch('components').fetch('schemas').fetch('PointerAppearance')
raise 'pointer appearance contract changed' unless
  appearance.dig('properties','shape','enum') == %w[arrow hand precision] &&
  appearance.dig('properties','palette','enum') == %w[pearl obsidian neon amber] &&
  appearance.dig('properties','size_px','minimum') == 24 &&
  appearance.dig('properties','size_px','maximum') == 64 &&
  appearance['additionalProperties'] == false &&
  settings.dig('properties','effective','required').include?('pointer')
raise 'settings durability receipt missing' unless settings['required'].include?('storage')
# ADR 0188: the frame clock's rate is "auto" or 10-240 Hz, in the document
# and in what the server reports using.
animation_hz = { 'oneOf' => [{ 'type' => 'string', 'enum' => ['auto'] },
                             { 'type' => 'integer', 'minimum' => 10, 'maximum' => 240 }] }
raise 'effects_animation_hz schema drift' unless
  settings.dig('properties','document','properties','server','properties','effects_animation_hz')
          &.slice('oneOf') == animation_hz &&
  settings.dig('properties','effective','properties','effects_animation_hz')&.slice('oneOf') == animation_hz
raise 'login policy schema missing' unless
  settings.dig('properties','document','properties','login','$ref') == '#/components/schemas/LoginPolicy'
raise 'effective login restart reporting missing' unless
  settings.dig('properties','effective','required').include?('login_restart_required')
policy = schema.fetch('components').fetch('schemas').fetch('LoginPolicy')
raise 'login fallback contract changed' unless
  policy.dig('properties','fallback','enum') == %w[first_available wait]
settings = schema.fetch('components').fetch('schemas').fetch('Settings')
auxiliary = settings.dig('properties','document','properties','auxiliary_displays')
raise 'saved auxiliary binding schema missing' unless auxiliary &&
  auxiliary['maxItems'] == 16 &&
  auxiliary.dig('items','$ref') == '#/components/schemas/AuxiliaryDisplayBinding'
binding = schema.fetch('components').fetch('schemas').fetch('AuxiliaryDisplayBinding')
raise 'auxiliary binding shape changed' unless binding['required'] == %w[output pane_ordinal] &&
  binding.dig('properties','pane_ordinal','maximum') == 64
layouts = settings.dig('properties','document','properties','display_layouts')
raise 'per-display layout bounds missing' unless layouts && layouts['maxProperties'] == 16 &&
  layouts.dig('additionalProperties','properties','columns','maximum') == 8 &&
  layouts.dig('additionalProperties','properties','rows','maximum') == 8
raise 'live auxiliary apply schema missing' unless
  paths.dig('/v1/auxiliary-displays/apply','post','responses','202','content','application/json','schema','$ref') ==
    '#/components/schemas/AuxiliaryDisplays'
login = schema.fetch('components').fetch('schemas').fetch('LoginManager')
raise 'login identity observation missing' unless login['required'].include?('identity') &&
  login.dig('properties','identity','$ref') == '#/components/schemas/LoginIdentity'
identity = schema.fetch('components').fetch('schemas').fetch('LoginIdentity')
raise 'login identity states changed' unless
  identity.dig('properties','state','enum') == %w[waiting verified rejected unavailable]
raise 'native desktop association missing' unless login['required'].include?('desktop') &&
  login.dig('properties','desktop','$ref') == '#/components/schemas/LoginDesktopAssociation'
desktop = schema.fetch('components').fetch('schemas').fetch('LoginDesktopAssociation')
raise 'native desktop association states changed' unless
  desktop.dig('properties','state','enum') == %w[inactive waiting ready error]
raise 'native client collection missing' unless desktop['required'].include?('clients') &&
  desktop.dig('properties','clients','maxItems') == 16 &&
  desktop.dig('properties','clients','items','properties','row','minimum') == -32767

observation_path = paths.fetch('/v1/diagnostics/observation')
observation_get = observation_path.fetch('get')
raise 'observation operation id changed' unless
  observation_get.fetch('operationId') == 'getObservation'
raise 'observation schema changed' unless
  observation_get.dig('responses', '200', 'content', 'application/json',
                       'schema', '$ref') == '#/components/schemas/Observation'
observation = schema.fetch('components').fetch('schemas').fetch('Observation')
render_output = schema.fetch('components').fetch('schemas').fetch('Diagnostics')
  .dig('properties', 'render', 'properties', 'outputs', 'items')
scanout = render_output&.dig('properties', 'kms_scanout')
raise 'per-output KMS scanout telemetry contract missing' unless scanout &&
  scanout['required'].sort == %w[available flip_completions vblank_sequence
                                  last_vblank_timestamp_us vblank_span_count
                                  vblank_span_us observed_refresh_hz
                                  pointer_change_requests pointer_frame_deferred
                                  pointer_frame_submissions].sort &&
  scanout['additionalProperties'] == false
performance = schema.fetch('components').fetch('schemas')
  .fetch('RuntimeDiagnostics').dig('properties', 'performance')
raise 'pointer-position transition counter contract missing' unless
  performance && performance['required'].include?('pointer_position_changes') &&
  performance.dig('properties', 'pointer_position_changes', 'type') == 'integer'
required_observation_fields = %w[observation_version captured_monotonic_us
                                  consistency version server diagnostics runtime
                                  graphics displays audio audio_cards input_devices
                                  input_routes topology fonts settings login
                                  sessions effects overlays]
missing_observation_fields = required_observation_fields -
  observation.fetch('required')
raise "observation fields missing #{missing_observation_fields.inspect}" unless
  missing_observation_fields.empty?
raise 'server resource link for observation is missing' unless
  schema.fetch('components').fetch('schemas').fetch('ServerDetails')
    .dig('properties', 'resources', 'properties', 'observation')

session_path = paths.fetch('/v1/terminal-sessions/{session_id}')
hotplug = schema.fetch('components').fetch('schemas').fetch('Diagnostics')
  .dig('properties', 'render', 'properties', 'hotplug')
raise 'hotplug diagnostics contract missing' unless hotplug &&
  hotplug['required'].sort == %w[supported observer inventory_revision scans last_scan_ms error].sort &&
  hotplug.dig('properties','observer','enum').sort == ['unavailable','periodic','uevent+periodic'].sort &&
  hotplug['additionalProperties'] == false
raise 'session path must not accept terminal input directly' if session_path.key?('post')
raise 'session path lost GET' unless session_path.key?('get')
raise 'session path lost PATCH' unless session_path.key?('patch')
raise 'session path lost DELETE' unless session_path.key?('delete')

input_path = paths.fetch('/v1/terminal-sessions/{session_id}/input')
post = input_path.fetch('post')
raise 'terminal input operation id changed' unless post.fetch('operationId') == 'sendTerminalInput'
raise 'terminal input schema changed' unless
  post.dig('requestBody', 'content', 'application/json', 'schema', '$ref') ==
  '#/components/schemas/TerminalInput'
raise 'terminal input receipt schema changed' unless
  post.dig('responses', '202', 'content', 'application/json', 'schema', '$ref') ==
  '#/components/schemas/TerminalInputReceipt'

puts "API_SCHEMA_PASS paths=#{paths.length} observation=/v1/diagnostics/observation terminal_input=/v1/terminal-sessions/{session_id}/input"
