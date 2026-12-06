-- @id media-shelf
-- @version 1
-- @api 1
-- @name 随身影音
-- @perm file,audio,timer,net
-- @layout directory

local library = app.module('library')
local phone = app.module('phone')
local page = ui.page()
local heading = ui.label(page, '')
local cover = app.asset('harbor.bin')
local image = ui.image(page, cover)
local action, index, clock, playing_audio = nil, 1, nil, false
local frames

local function stop()
    if clock then timer.cancel(clock); clock = nil end
    if playing_audio then audio.stop(); playing_audio = false end
end

local function title()
    heading:set_text(library.title(index))
end

local function turn(step)
    stop()
    index = (index - 1 + step) % #library.pages + 1
    if index == 2 and not frames then
        frames = {}
        for n = 1, 6 do frames[n] = app.asset('sail' .. n .. '.bin') end
    end
    image:set_src(index == 2 and frames[1] or cover)
    title()
    action:set_value(library.pages[index].action)
end

local function open()
    stop()
    if index == 1 then
        playing_audio = audio.play(app.asset('chime.wav'))
        if not playing_audio then ui.toast('声音播放失败') end
    elseif index == 2 then
        local n = 1
        image:set_src(frames[n])
        clock = timer.every(320, function()
            n = n + 1
            image:set_src(frames[n])
            if n == #frames then stop() end
        end)
    else
        phone.read()
    end
end

action = ui.row(page, '>', '打开', open)
local bar = ui.grid(page, 4, 60, 32)
ui.button(bar, 60, 32, '上页', function() turn(-1) end)
ui.button(bar, 60, 32, '收藏', function() library.toggle(index); title() end)
ui.button(bar, 60, 32, '下页', function() turn(1) end)
ui.button(bar, 60, 32, '退出', function() stop(); sys.exit() end)
turn(0)
