init = function()
  local pair = wrk.format("GET", "/plaintext") .. wrk.format("GET", "/json")
  batch = string.rep(pair, 8)
end

request = function()
  return batch
end
