local M = {}
M.pages = {
    {name = '灯塔小调', action = '播放声音'},
    {name = '帆影短片', action = '播放短片'},
    {name = '手机文本', action = 'BLE 读取'},
}

local path = app.data('favorites.txt')
local bits = '000'
local writable = true
if file.exists(path) then
    local raw = file.size(path) == 8 and file.read(path)
    bits = raw and raw:match('^MS1 ([01][01][01])\n$')
    writable = bits ~= nil and bits ~= false
end

function M.title(index)
    local state = '存档异常'
    if writable then
        state = bits:sub(index, index) == '1' and '已收藏' or '未收藏'
    end
    return M.pages[index].name .. ' / ' .. state
end

function M.toggle(index)
    if not writable then ui.toast('请检查收藏文件'); return end
    local flag = bits:sub(index, index) == '1' and '0' or '1'
    local next_bits = bits:sub(1, index-1) .. flag .. bits:sub(index+1)
    local raw = 'MS1 ' .. next_bits .. '\n'
    if file.write(path, raw) and file.read(path) == raw then
        bits = next_bits
    else
        writable = false
        ui.toast('收藏保存失败')
    end
end

return M
