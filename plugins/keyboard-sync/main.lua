local input, channel = p2p.input, p2p.channel

if p2p.session.role() == "host" then
    local last_caps, last_num
    local peer_seen = false
    p2p.session.on("connected", function()
        last_caps, last_num = nil, nil
        if peer_seen then channel.send("ready", "") end
    end)
    channel.on_message(function(kind, value)
        if kind == "hello" and value == "" then
            peer_seen = true
            last_caps, last_num = nil, nil
            channel.send("ready", "")
            return
        end
        if kind ~= "state" or #value ~= 3 then return end
        local caps, num, ime = value:sub(1, 1), value:sub(2, 2), value:sub(3, 3)
        if (caps ~= "0" and caps ~= "1") or (num ~= "0" and num ~= "1") or
            (ime ~= "0" and ime ~= "1" and ime ~= "-") then return end
        if caps ~= last_caps and input.set_lock("caps_lock", caps == "1") then last_caps = caps end
        if num ~= last_num and input.set_lock("num_lock", num == "1") then last_num = num end
        if ime ~= "-" then input.set_ime(ime == "1") end
    end)
    return
end

local enabled = p2p.config.get("enabled", false) == true
local ready, last = false, nil
local last_reason
local function sync()
    if not enabled then return end
    if not ready then
        channel.send("hello", "")
        return
    end
    local state = input.get_state()
    if state.caps_lock == nil or state.num_lock == nil then return end
    local caps = state.caps_lock and "1" or "0"
    local num = state.num_lock and "1" or "0"
    local ime = state.ime_open == nil and "-" or (state.ime_open and "1" or "0")
    local value = caps .. num .. ime
    if value ~= last and channel.send("state", value) then last = value end
end

local menu
menu = p2p.ui.add_menu({menu = "input", section = "sync", order = 10,
    label = "同步键盘状态到远端", checked = enabled, on_click = function()
        enabled = not enabled
        ready, last = false, nil
        if not enabled then input.use_lock_sync(false) end
        local saved = p2p.config.set("enabled", enabled)
        p2p.ui.set_checked(menu, enabled)
        if not saved then p2p.ui.notify("键盘同步设置仅在本次连接生效", "warning")
        else p2p.ui.notify(enabled and "正在等待远端键盘插件" or "已关闭键盘状态同步") end
        sync()
    end
})

channel.on_message(function(kind, value)
    if enabled and kind == "ready" and value == "" then
        ready, last, last_reason = true, nil, nil
        input.use_lock_sync(true)
        sync()
    elseif enabled and kind == "unavailable" then
        ready, last = false, nil
        input.use_lock_sync(false)
        local reasons = {
            no_user_logged_in = "远端当前无人登录桌面",
            desktop_locked = "远端桌面已锁屏，键盘同步已暂停",
            plugin_disabled = "远端用户已停用键盘同步",
            agent_offline = "远端用户态服务暂不可用",
            user_logged_out = "远端用户已注销，键盘同步已暂停"
        }
        if reasons[value] and value ~= last_reason then p2p.ui.notify(reasons[value], "warning", value) end
        last_reason = value
    end
end)

input.on_state_change(sync)
p2p.timer.every(750, sync)
