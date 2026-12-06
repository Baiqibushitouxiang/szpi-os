-- @name 家居开关
-- @desc 根据设备上报显示开关状态，通过 MQTT 发出控制指令
-- @perm file,json,mqtt,ui,sys,timer

local config_path = "/sdcard/scripts/home_panel.json"
local page = ui.page()
local state_label = ui.label(page, "设备上报：未知")
local status = ui.label(page, "")

local function valid_topic(s)
    return type(s) == "string" and #s > 0 and #s <= 79 and not s:find("[%z+#]")
end

local function valid_credential(s)
    return s == nil or (type(s) == "string" and not s:find("%z"))
end

local data = file.read(config_path)
local cfg = data and json.decode(data)
if type(cfg) ~= "table" or type(cfg.broker) ~= "string"
        or not cfg.broker:match("^mqtts?://[^/%s@]+$") or cfg.broker:find("%z")
        or not valid_topic(cfg.state_topic) or not valid_topic(cfg.command_topic)
        or cfg.state_topic == cfg.command_topic or not valid_credential(cfg.username)
        or not valid_credential(cfg.password) then
    status:set_text("请检查 TF 卡配置\nscripts/home_panel.json")
    return
end

local names = { ON = "开", OFF = "关" }
local confirmed, pending, timeout
local client, online = false, false
local retry_at = 0

local function show_state(value)
    confirmed = value
    state_label:set_text("设备上报：" .. (names[value] or "未知"))
end

local function cancel_timeout()
    if timeout then timer.cancel(timeout) end
    timeout = nil
end

local function wait_for_report()
    cancel_timeout()
    timeout = timer.after(5000, function()
        status:set_text(pending and "指令超时，未收到确认" or "同步超时，等待设备上报")
        pending, timeout = nil, nil
    end)
end

-- 收消息和点击都可能先于下一次定时检查。
local function check_link()
    local connected = client and mqtt.is_connected()
    if connected ~= online then
        online = connected
        pending = nil
        show_state(nil)
        if online then
            status:set_text("MQTT 已连接，等待状态")
            wait_for_report()
        else
            status:set_text("MQTT 离线，等待重连")
            cancel_timeout()
        end
    end
    return online
end

local function reported(topic, value)
    if not check_link() or topic ~= cfg.state_topic then return end
    if value == "OFFLINE" then
        show_state(nil)
        pending = nil
        cancel_timeout()
        status:set_text("设备离线")
    elseif names[value] then
        show_state(value)
        if not pending or value == pending then
            pending = nil
            cancel_timeout()
            status:set_text("MQTT 已连接")
        end
    end
end

local function tick()
    local now = sys.uptime()
    if not client and now >= retry_at then
        local user = cfg.username ~= "" and cfg.username or nil
        local pass = cfg.password ~= "" and cfg.password or nil
        client = mqtt.connect(cfg.broker, user, pass)
        -- 单订阅槽会在首次连接及每次重连时自动订阅。
        if client and not mqtt.subscribe(cfg.state_topic, 1, reported) then
            mqtt.disconnect()
            client = false
        end
        retry_at = now + 5
        status:set_text(client and "MQTT 离线，正在连接" or "MQTT 启动失败，等待重试")
    end
    check_link()
end

local function send(target)
    if not check_link() then
        ui.toast("MQTT 离线")
    elseif not confirmed then
        ui.toast("等待设备上报")
    elseif pending then
        ui.toast("等待设备确认")
    -- QoS 0 的瞬时指令，重连时只同步状态。
    elseif mqtt.publish(cfg.command_topic, target, 0) then
        pending = target
        wait_for_report()
        status:set_text("已请求" .. names[target] .. "，等待确认")
    elseif check_link() then
        status:set_text("指令发送失败")
    end
end

local row = ui.grid(page, 2, 112, 44)
ui.button(row, 112, 44, "打开", function() send("ON") end)
ui.button(row, 112, 44, "关闭", function() send("OFF") end)
tick()
-- 离开脚本页时，运行时销毁定时器、订阅及 MQTT 客户端。
timer.every(250, tick)
