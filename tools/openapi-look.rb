#!/usr/bin/env ruby
# frozen_string_literal: true

# The API description of the look-only key (ADR 0249) as JSON on standard
# output: openapi/blit-0.1.yaml with only the calls marked x-look-only-key and
# what they refer to. Made when it is wanted, never kept.

require 'json'
require 'yaml'

document = YAML.safe_load(File.read(File.join(__dir__, '../openapi/blit-0.1.yaml')), aliases: true)
paths = document['paths'].filter_map do |path, item|
  calls = item.select { |_, call| call.is_a?(Hash) && call['x-look-only-key'] }
  [path, calls.transform_values { |call| call.reject { |key, _| key == 'x-look-only-key' } }] unless calls.empty?
end.to_h
abort 'openapi-look: no call is marked x-look-only-key' if paths.empty?

components = {}
collect = lambda do |node|
  case node
  when Hash
    if (reference = node['$ref'])
      _, _, kind, name = reference.split('/')
      unless components.dig(kind, name)
        (components[kind] ||= {})[name] = document.dig('components', kind, name) or abort "openapi-look: no #{reference}"
        collect.call(components[kind][name])
      end
    end
    node.each_value(&collect)
  when Array then node.each(&collect)
  end
end
collect.call(paths)
components['securitySchemes'] = document.dig('components', 'securitySchemes') if document.dig('components', 'securitySchemes')
puts JSON.pretty_generate(
  { 'openapi' => document['openapi'],
    'info' => document['info'].merge('title' => 'Blit, look only') }
    .merge(document.key?('security') ? { 'security' => document['security'] } : {})
    .merge('paths' => paths, 'components' => components)
)
