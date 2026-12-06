local M = {}
local url = 'https://www.w3.org/robots.txt'

function M.read()
    if type(net.phone_get) ~= 'function' then
        ui.toast('当前固件未提供手机代理')
        return
    end
    local body, status = net.phone_get(url)
    if body == nil then
        ui.dialog('手机读取失败', tostring(status))
        return
    end
    -- 手机返回的正文只作文本显示；限制长度并保持 UTF-8 字符完整。
    local text = body:gsub('%c+', ' ')
    if not utf8.len(text) then text = '正文不是 UTF-8 文本' end
    local cut = utf8.offset(text, 121)
    if cut then text = text:sub(1, cut - 1) .. '…' end
    ui.dialog('HTTP ' .. tostring(status), text ~= '' and text or '空正文')
end

return M
