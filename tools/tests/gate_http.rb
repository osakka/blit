# frozen_string_literal: true

# One JSON request to a gate's server (#231). Answers [status, body]: the body
# parsed, nil when empty, the raw text when it is not JSON. A status is never
# an error here, since a refusal is often what a gate asserts. A connection
# that fails raises, and so does an answer that stalls 20 s (a GET is tried
# twice, by Net::HTTP itself).
#
# One contract and no options. A gate that needs another (a raw response, its
# own headers, a short timeout that is itself the assertion) keeps its own.

require 'json'
require 'net/http'

def gate_request(base, method, path, body = nil, revision = nil)
  request = Net::HTTP.const_get(method.capitalize).new(base + path)
  request['Content-Type'] = 'application/json'
  request['If-Match'] = revision.to_s if revision
  request.body = JSON.generate(body) if body
  response = Net::HTTP.start(base.host, base.port, read_timeout: 20) { |http| http.request(request) }
  text = response.body.to_s
  [response.code.to_i, text.empty? ? nil : (JSON.parse(text) rescue text)]
end
