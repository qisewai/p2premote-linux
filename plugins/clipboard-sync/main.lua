local channel = p2p.channel
local clipboard = p2p.clipboard
local viewer = p2p.session.role() == "viewer"
local ready, retry, last_sent = false, nil, nil
local peer_seen = false
local manual = false
local copy

local function digest(text)
    if text and #text > 0 and #text <= 60 * 1024 then
        return p2p.crypto.sha256(text)
    end
end

local function publish(text)
    local hash = digest(text)
    if not hash then
        last_sent = nil
    elseif ready and hash ~= last_sent and channel.send("text", text) then
        last_sent = hash
    end
end

local function negotiate()
    if retry or clipboard.get_text() == nil then return end
    local attempts = 1
    channel.send("hello", "")
    retry = p2p.timer.every(500, function()
        if attempts >= 12 then
            p2p.timer.cancel(retry)
            retry = nil
        else
            attempts = attempts + 1
            channel.send("hello", "")
        end
    end)
end

p2p.session.on("connected", function()
    if viewer then negotiate()
    elseif peer_seen then ready = channel.send("ready", "") end
end)

p2p.session.on("disconnected", function()
    ready, last_sent = false, nil
    manual = false
    copy = nil
    if retry then p2p.timer.cancel(retry) end
    retry = nil
end)

local function request_id(text)
    if #text > 10 then return end
    local id = math.tointeger(text)
    return id and id > 0 and id <= 0xffffffff and tostring(id) == text
end

local function manual_request(kind, payload)
    if kind == "manual_hello" and payload == "1" and clipboard.get_text_now and clipboard.set_text_now then
        manual = channel.send("manual_ready", "1")
        if manual and clipboard.sequence then channel.send("copy_supported", "1") end
    elseif manual and kind == "watch_copy" and request_id(payload) and clipboard.sequence then
        local sequence = clipboard.sequence()
        if sequence and sequence ~= 0 and channel.send("copy_armed", payload .. "\n") then
            copy = {id = payload, sequence = sequence, deadline = p2p.timer.now_ms() + 2000}
        else
            copy = nil
            channel.send("text_error", payload .. "\nread_failed")
        end
    elseif manual and kind == "read_text" and request_id(payload) then
        copy = nil
        local text = clipboard.get_text_now()
        if text then channel.send("text_result", payload .. "\n" .. text)
        else channel.send("text_error", payload .. "\nread_failed") end
    elseif manual and kind == "write_text" then
        local separator
        for i = 2, math.min(11, #payload) do
            if payload:byte(i) == 10 then separator = i break end
        end
        if not separator then return end
        local id = payload:sub(1, separator - 1)
        if not request_id(id) then return end
        copy = nil
        local text = payload:sub(separator + 1)
        if #text > 0 and #text <= 60 * 1024 and clipboard.set_text_now(text) then
            channel.send("text_written", id .. "\n")
        else
            channel.send("text_error", id .. "\nwrite_failed")
        end
    end
end

clipboard.on_change(function(text)
    if copy and p2p.timer.now_ms() > copy.deadline then copy = nil end
    if copy and clipboard.sequence() ~= copy.sequence then
        local id = copy.id
        copy = nil
        channel.send("text_result", id .. "\n" .. text)
    elseif manual and not copy then
        -- Menu copies and cuts also change the host clipboard. The browser
        -- only needs to know where to paste, not what was copied.
        channel.send("clipboard_changed", "")
    end
    publish(text)
end)
channel.on_message(function(kind, text)
    if not viewer and (kind == "manual_hello" or kind == "read_text" or kind == "write_text" or kind == "watch_copy") then
        manual_request(kind, text)
    elseif kind == "hello" and not viewer and text == "" and clipboard.get_text() ~= nil then
        peer_seen = true
        ready = channel.send("ready", "") or ready
    elseif kind == "ready" and viewer and not ready and text == "" then
        ready = true
        if retry then p2p.timer.cancel(retry) end
        retry = nil
        last_sent = nil
        publish(clipboard.get_text())
    elseif kind == "unavailable" and viewer then
        ready, last_sent = false, nil
        if text == "desktop_locked" then negotiate() end
    elseif kind == "text" and ready then
        local hash = digest(text)
        if hash and hash ~= digest(clipboard.get_text()) and clipboard.set_text(text) then
            last_sent = hash
        end
    end
end)
