-- wrk script: a chat-completion-like JSON POST of about 2 KB
local messages = {}
for i = 1, 12 do
  messages[i] = string.format('{"role": "user", "content": "%s"}', string.rep("lorem ipsum dolor sit amet ", 5))
end
wrk.method = "POST"
wrk.body = '{"model": "gpt-4o", "stream": false, "messages": [' .. table.concat(messages, ", ") .. ']}'
wrk.headers["Content-Type"] = "application/json"
