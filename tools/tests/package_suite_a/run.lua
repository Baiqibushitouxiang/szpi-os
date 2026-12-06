-- 从仓库根目录运行：lua tools/tests/package_suite_a/run.lua
local ids = {pantry="file", splitbill="file", flashcards="file", resistor="sys", nonogram="sys"}
local passed = 0
local function eq(value, expected)
    assert(value == expected, ("实际 %s，预期 %s"):format(tostring(value), tostring(expected)))
end
local function contains(text, part) assert(text:find(part, 1, true), text .. " / " .. part) end
local function test(name, fn)
    fn()
    passed = passed + 1
    print("PASS " .. name)
end

local function launch(id, disk)
    local dir = "/sdcard/apps/" .. id .. "/"
    disk = disk or {}
    local app = {disk=disk, buttons={}, labels={}, inputs={}, controls={}, message=""}
    local env = {string=string, table=table, math=math, utf8=utf8, assert=assert, type=type,
                 pairs=pairs, ipairs=ipairs, tonumber=tonumber, tostring=tostring}
    local root = {children={}}
    local function widget(parent, kind)
        local w = {kind=kind, children={}}
        table.insert(parent.children, w)
        return w
    end
    env.sys = {exit=function() error(app, 0) end}
    env.ui = {
        page=function() return root end,
        toast=function(s) app.message = s end,
        label=function(p, text)
            local w = widget(p, "label")
            w.text = text
            function w:set_text(s) self.text = s end
            function w:set_size(width,height) self.w, self.h = width,height end
            table.insert(app.labels,w)
            return w
        end,
        input=function(p)
            local w = widget(p, "input")
            w.text, w.w, w.h = "", 296, 36
            function w:get_text() return self.text end
            table.insert(app.inputs,w)
            return w
        end,
        grid=function(p, cols, iw, ih)
            local w = widget(p, "grid")
            w.cols, w.iw, w.ih = cols, iw, ih
            w.w = cols*iw + (cols-1)*8 + 12
            return w
        end,
        button=function(p,width,height,name,fn)
            local w = widget(p,"button")
            w.w,w.h,w.click = width,height,fn
            function w:set_color(n) self.bg = n end
            function w:set_text_color(n) self.fg = n end
            app.buttons[name] = w
            table.insert(app.controls,w)
            return w
        end
    }
    if ids[id] == "file" then
        local function own(path)
            eq(path:sub(1,#dir),dir)
            local name = path:sub(#dir+1)
            assert(name:match("^state[12]%.txt$"),name)
            return name
        end
        env.file = {
            list=function(path)
                eq(path,dir)
                if disk.offline then return nil end
                local entries = {}
                for name, data in pairs(disk) do
                    if name:match("%.txt$") then
                        table.insert(entries,{name=name,size=#data,is_dir=false})
                    end
                end
                return entries
            end,
            read=function(path) return disk[own(path)] end,
            write=function(path,data)
                local name = own(path)
                if disk.fail then return false end
                disk[name] = disk.truncate and data:sub(1,#data//2) or data
                return true
            end,
        }
    end
    local filename = "packages/" .. id .. ".szapp"
    local f = assert(io.open(filename,"rb"))
    local source = f:read("a"):gsub("\r\n","\n")
    f:close()
    local meta_id, name, perm = source:match("^%-%- @id ([a-z]+)\n%-%- @version 1\n%-%- @api 1\n%-%- @name ([^\n]+)\n%-%- @perm ([a-z]+)\n")
    eq(meta_id,id); eq(perm,ids[id]); assert(utf8.len(name) and name:find("[\128-\255]"))
    assert(load(source,filename,"t",env))()
    local height = 24
    for i,w in ipairs(root.children) do
        if w.kind == "grid" then
            for _, child in ipairs(w.children) do
                assert(child.w <= w.iw and child.h <= w.ih)
            end
            local rows = math.ceil(#w.children/w.cols)
            w.h = 12 + rows*w.ih + (rows-1)*10
        end
        assert(w.w <= 296)
        height = height + w.h + (i > 1 and 8 or 0)
    end
    assert(height <= 212, id .. " 页面过高 " .. height)
    function app:press(key, text)
        if text then self.inputs[1].text = text end
        self.message = ""
        assert(self.buttons[key],key).click()
        return self.labels[1].text
    end
    function app:exit()
        local ok, reason = pcall(self.press,self,"退出")
        eq(ok,false); eq(reason,self)
    end
    return app
end

test("pantry quantities, threshold and filtered navigation", function()
    local a = launch("pantry")
    a:press("新增","米"); a:press("加一"); a:press("加一"); a:press("加一")
    a:press("新增","盐"); a:press("筛选")
    contains(a:press("下一项"),"盐")
    a:press("减一"); contains(a.message,"范围")
    a:press("筛选"); a:press("上一项")
    contains(a:press("设下限","3"),"数量 3   补货下限 3")
    contains(a:press("筛选"),"低库存  米")
    a:press("新增","米"); contains(a.message,"已存在")
    a:exit()
    local again = launch("pantry",a.disk)
    contains(again.labels[1].text,"数量 3")
end)

test("pantry interrupted writes, damaged files and unavailable card", function()
    local a = launch("pantry")
    a:press("新增","米"); a.disk.fail = true
    contains(a:press("加一"),"数量 0"); contains(a.message,"保存失败")
    a.disk.fail, a.disk.truncate = false, true
    a:press("加一"); contains(a.message,"保存失败")
    local b = launch("pantry",a.disk)
    contains(b.message,"完整存档"); contains(b.labels[1].text,"数量 0")
    b.disk["state1.txt"] = "broken"
    local c = launch("pantry",b.disk)
    c:press("新增","新"); contains(c.message,"只读"); eq(c.disk["state1.txt"],"broken")
    c = launch("pantry",{offline=true}); c:press("新增","新"); contains(c.message,"只读")
end)

test("splitbill cumulative cents, rounding, transfer ledger and reset", function()
    local a = launch("splitbill")
    for _,name in ipairs({"甲","乙","丙"}) do a:press("加成员",name) end
    a:press("记付款","10.001"); contains(a.message,"两位小数")
    a:press("换成员"); contains(a:press("记付款","10.00"),"应摊 3.34")
    a:press("加成员","丁"); contains(a.message,"固定")
    contains(a:press("清算"),"乙 付给 甲")
    contains(a:press("清算"),"3.33")
    a:press("换成员"); a:press("记付款","1.01")
    contains(a:press("明细"),"甲 付款 10.00"); contains(a:press("明细"),"乙 付款 1.01")
    a:exit()
    local b = launch("splitbill",a.disk)
    contains(b.labels[1].text,"总计 11.01")
    contains(b:press("清算"),"2.66"); contains(b:press("清算"),"3.67")
    b:press("新账本"); b:press("换成员"); b:press("新账本")
    contains(b.labels[1].text,"再点"); contains(b:press("新账本"),"空账本")
    contains(launch("splitbill",a.disk).labels[1].text,"空账本")
end)

test("flashcards decks, front/back, review order and saved scores", function()
    local a = launch("flashcards")
    a:press("选组","英语")
    for _,pair in ipairs({{"cat","猫"},{"dog","狗"}}) do
        a:press("添卡",pair[1]); a:press("添卡",pair[2])
    end
    contains(a.labels[1].text,"正面  cat")
    a:press("熟悉"); contains(a.message,"先翻")
    contains(a:press("翻面"),"背面  猫")
    contains(a:press("熟悉"),"正面  dog")
    a:press("翻面"); contains(a:press("生疏"),"本轮结束")
    contains(a:press("复习"),"正面  dog")
    a:press("添卡","dog"); contains(a.message,"已有")
    a:exit()
    local b = launch("flashcards",a.disk)
    contains(b:press("换组"),"正面  dog")
    b:press("翻面"); b:press("生疏"); contains(b.labels[1].text,"熟悉 1")
end)

test("resistor four bands, exact reverse and boundaries", function()
    local a = launch("resistor")
    contains(a.labels[1].text,"4.7 kΩ"); contains(a.labels[1].text,"±5%")
    contains(a:press("误差"),"±10%")
    for _,pair in ipairs({{"0.1","棕 黑 银"},{"2.2","红 红 金"},{"4700","黄 紫 红"},
                         {"4.7k","黄 紫 红"},{"1M","棕 黑 绿"},{"99G","白 白 白"}}) do
        contains(a:press("反算",pair[1]),pair[2]); contains(a.labels[1].text,"±10%")
    end
    local before = a.labels[1].text
    for _,value in ipairs({"0","0.01","123","100G","NaN","1e3"}) do
        eq(a:press("反算",value),before); assert(#a.message > 0)
    end
    contains(a:press("倍率"),"×10^-2"); contains(a:press("首位"),"棕 白")
    contains(a:press("次位"),"棕 黑"); a:exit()
end)

test("nonogram all clues uniquely solvable, marks and retained levels", function()
    local a = launch("nonogram")
    local function clue(mask)
        local bits = ""
        for bit = 0,3 do bits = bits .. ((mask >> bit) & 1) end
        local nums = {}
        for run in bits:gmatch("1+") do nums[#nums+1] = #run end
        return #nums == 0 and "0" or table.concat(nums," ")
    end
    for level = 1,5 do
        eq(a.labels[1].text,level .. "/5")
        local matches, solution = 0, nil
        for board = 0,65535 do
            local ok = true
            for r = 0,3 do
                if clue((board >> (4*r)) & 15) ~= a.labels[6+r].text then ok = false; break end
            end
            if ok then
                for c = 0,3 do
                    local col = 0
                    for r = 0,3 do col = col | (((board >> (r*4+c)) & 1) << r) end
                    if clue(col) ~= a.labels[c+2].text then ok = false; break end
                end
            end
            if ok then matches, solution = matches+1,board end
        end
        eq(matches,1)
        a:press("校验"); contains(a.message,"尚未完成")
        for i=0,15 do
            local b = a.controls[i+1]
            b.click()
            if (solution >> i) & 1 == 0 then b.click(); assert(b.fg ~= b.bg) end
        end
        a:press("校验"); contains(a.message,"关完成")
        a:press("下关")
    end
    eq(a.labels[1].text,"1/5"); a:press("校验"); contains(a.message,"关完成")
    a:exit()
end)
print(("%d functional groups passed"):format(passed))
