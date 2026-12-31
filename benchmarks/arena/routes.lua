-- Construct the same request sequence once per thread for both revisions.
-- Cycle through all 512 IDs in a permuted order, avoiding adjacent repeats.
local batches, index = {}, 0
init = function(args)
    local width = tonumber(args[1]) or 1
    local short = args[2] == "short"
    for offset = 0, 511, width do
        local batch = {}
        for j = 0, width - 1 do
            local id = 1000 + ((offset + j) * 137) % 512
            batch[j+1] = wrk.format("GET", short and ("/r/" .. id) or "/api/v1/" .. id .. "/summary")
        end
        batches[#batches+1] = table.concat(batch)
    end
end

request = function()
    index = index % #batches + 1
    return batches[index]
end
