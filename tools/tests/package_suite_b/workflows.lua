local root, id = assert(arg[1]), assert(arg[2])
local f = assert(io.open(root.."/"..id..".szapp", "rb"))
local source = f:read("a")
f:close()
local titles = {packing="行李清单", habit="习惯打卡", loanbook="物品借还簿",
                mastermind="密码破译", tournament="循环赛记分台"}
local perm = id=="mastermind" and "sys" or "file"
local manifest = "-- @id "..id.."\n-- @version 1\n-- @api 1\n-- @name "..titles[id].."\n-- @perm "..perm.."\n"
assert(source:sub(1,#manifest)==manifest)
local dir = "/sdcard/apps/"..id.."/"
local disk, date = {}, {year=2024, month=3, day=1}
local state, fault, directory_missing
local writes, newest = 0, nil

-- 每次启动独立环境，仅共享模拟 TF 卡。脚本看不到宿主的 io、os、load、json 或 timer。
local function launch()
    state = {buttons={}, inputs={}, labels={}, toast="", pages=0}
    local ui, files = {}, {}
    function ui.page() state.pages=state.pages+1; return {} end
    function ui.list(parent, title) assert(parent and title==titles[id]); return {} end
    function ui.grid(parent, cols,w,h) assert(parent and cols*w+8*(cols-1)+12<=280 and h>0); return {} end
    function ui.label(parent,text)
        local widget = {text=text}
        function widget:set_text(t) assert(type(t)=="string"); self.text=t end
        state.labels[#state.labels+1]=widget
        return widget
    end
    function ui.button(parent,w,h,text,cb)
        assert(parent and w>0 and h>0 and not state.buttons[text] and type(cb)=="function")
        state.buttons[text]=cb
        return {set_color=function() end, set_text_color=function() end}
    end
    function ui.input(parent, hint)
        local widget = {text="", hint=hint, get_text=function(self) return self.text end}
        state.inputs[#state.inputs+1]=widget
        return widget
    end
    function ui.toast(s) state.toast=s end
    function ui.dialog(title,msg,ok,cancel)
        assert(not state.modal and ok and cancel); state.modal={ok,cancel}
    end
    function files.list(path)
        assert(path==dir)
        if directory_missing then return nil end
        local list={}
        for path in pairs(disk) do list[#list+1]={name=path:sub(#dir+1),dir=false,size=#disk[path]} end
        return list
    end
    function files.read(path)
        assert(path:sub(1,#dir)==dir)
        if fault=="unreadable" then return nil end
        return disk[path]
    end
    function files.write(path,data)
        assert(path==dir.."state1.dat" or path==dir.."state2.dat")
        writes=writes+1; newest=path
        if fault=="short" or fault=="verify" then
            disk[path]=data:sub(1,#data//2)
            return fault=="verify"
        end
        disk[path]=data
        return true
    end
    local gen, seed = {}, 0
    for k,v in pairs(math) do gen[k]=v end
    function gen.random(n)
        local sequence={1,1,2,3,4,5,6,6}
        seed=seed+1; assert(n==6); return sequence[(seed-1)%#sequence+1]
    end
    local env={ui=ui,sys={localtime=function() return date end,exit=function() end},
        math=gen,string=string,table=table,utf8=utf8,tonumber=tonumber,tostring=tostring,
        pairs=pairs,ipairs=ipairs}
    if perm=="file" then env.file=files end
    assert(load(source,"@"..id,"t",env))()
    assert(state.pages==1)
end
local function tap(text)
    assert(not state.modal)
    assert(state.buttons[text],text)()
end
local function confirm(yes)
    local dialog=assert(state.modal)
    state.modal=nil
    dialog[yes and 1 or 2]()
end
local function input(i,text) assert(state.inputs[i]).text=text end
local function shows(s)
    for _,w in ipairs(state.labels) do if w.text:find(s,1,true) then return true end end
end
local function visible(s) assert(shows(s), "missing label: "..s) end
local function toast(s) assert(state.toast:find(s,1,true),state.toast.." != "..s) end

local cases={}
function cases.packing()
    tap("用模板"); confirm(false); visible("清单为空")
    tap("用模板"); confirm(true); visible("0/4 件")
    tap("装入一件"); tap("装入一件"); visible("1/4 件")
    input(1,"药盒"); input(2,"3"); tap("添加"); visible("4/4  药盒")
    tap("装入一件"); tap("装入一件"); input(2,"1"); tap("改数量"); visible("已装 1 / 计划 1")
    tap("存模板"); confirm(true); visible("自定义")
    launch(); visible("2/5 件")
    for _=1,3 do tap("换模板") end
    tap("用模板"); confirm(true); visible("0/5 件")
    for _,n in ipairs({1,2,1,1}) do for _=1,n do tap("装入一件") end; tap("下一项") end
    visible("5/5 件  已齐")
    tap("取出一件"); visible("4/5 件")
    tap("删除项"); confirm(true); visible("4/4 件  已齐")
end
function cases.habit()
    input(2,"读书"); tap("添加习惯")
    for _,d in ipairs({"2024-03-01","2024-02-28","2024-02-29"}) do input(1,d);tap("打卡") end
    visible("累计 3 天  连续 3 天"); visible("最长 3 天")
    tap("打卡"); toast("已打卡"); tap("较早记录"); visible("2024-02-29")
    input(1,"2023-02-29"); tap("打卡"); toast("日期无效")
    input(1,"2024-03-02"); tap("打卡"); toast("日期无效")
    launch(); visible("累计 3 天  连续 3 天")
    input(1,"2024-02-29"); tap("撤销该日"); visible("累计 2 天  连续 1 天")
    date.day=3; launch(); visible("连续 0 天")
    input(2,"散步"); tap("添加习惯"); tap("打卡"); visible("累计 1 天  连续 1 天")
    tap("上一习惯"); visible("读书")
    date.year,date.month,date.day=2025,1,1
    input(2,"跑步");tap("添加习惯")
    for _,d in ipairs({"2024-12-30","2025-01-01","2024-12-31"}) do input(1,d);tap("打卡") end
    visible("累计 3 天  连续 3 天")
end
function cases.loanbook()
    input(1,"工具箱");input(2,"小林");input(3,"2024-03-02");tap("登记借出")
    visible("小林"); tap("登记借出"); toast("尚未归还")
    date.day=2; launch(); visible("今天到期")
    date.day=4; launch(); visible("已逾期 2 天")
    tap("确认归还");confirm(false);visible("借出中  1/1")
    tap("确认归还");confirm(true);visible("借出中  0/0")
    tap("切换历史");visible("归还  2024-03-04");visible("2024-03-02")
    launch();input(1,"工具箱");input(2,"小周");input(3,"2024-04-31");tap("登记借出");toast("到期日")
    input(3,"2024-04-30");tap("登记借出");visible("小周")
    tap("切换历史");visible("小林")
end
function cases.mastermind()
    local function guess(colors)
        for _,c in ipairs(colors) do tap(c) end
        tap("提交")
    end
    tap("提交");toast("四个颜色")
    tap("绿");tap("退一格")
    guess({"蓝","红","红","红"});visible("全中1 色中2")
    tap("新局");confirm(false);visible("第 2/10 次")
    guess({"红","红","蓝","黄"});visible("已破译");visible("全中4 色中0")
    tap("新局");visible("第 1/10 次")
    for _=1,10 do guess({"红","红","红","红"}) end
    visible("机会用完  绿 紫 橙 橙");tap("新局");visible("第 1/10 次")
    assert(writes==0 and state.pages==1)
end
function cases.tournament()
    local function join(s) input(2,s);tap("加入队伍") end
    local function fixture(n)
        local seen, rounds={},{}
        for _=1,n*(n-1)//2 do
            local text
            for _,w in ipairs(state.labels) do if w.text:find("  待赛",1,true) then text=w.text end end
            local round,a,b=assert(text):match("第 (%d+) 轮.-\n(%S+) 对 (%S+)")
            assert(round and a~=b)
            rounds[round]=rounds[round] or {}
            local r=rounds[round]
            assert(not r[a] and not r[b]);r[a],r[b]=true,true
            local pair=a<b and a..b or b..a;assert(not seen[pair]);seen[pair]=true
            tap("下一场")
        end
        local total=0
        for _,r in pairs(rounds) do
            local players=0;for _ in pairs(r) do players=players+1 end
            assert(players==n-n%2);total=total+1
        end
        assert(total==n-1+n%2)
    end
    for _,s in ipairs({"甲","乙","丙","丁","戊"}) do join(s) end
    tap("生成赛程");fixture(5)
    tap("新赛事");confirm(true)
    for _,s in ipairs({"A","B","C","D"}) do join(s) end
    tap("生成赛程");fixture(4)
    input(1,"2:1");tap("保存比分");visible("1. A  1 / 3 / +1")
    launch();visible("已赛 1/6");visible("2:1")
    input(1,"0:0");tap("保存比分");confirm(false);visible("2:1")
    tap("保存比分");confirm(true);visible("1. A  1 / 1 / +0")
    tap("下一场");input(1,"3:0");tap("保存比分");visible("1. B  1 / 3 / +3")
    join("E");toast("已锁定");launch();visible("已赛 2/6")
    tap("新赛事");confirm(true)
    for i=1,12 do join("队"..i) end
    join("候补");toast("最多 12 队");tap("生成赛程");fixture(12)
    tap("新赛事");confirm(true)
    join("第一代表队蓝色分队");join("第二代表队红色分队");tap("生成赛程")
    visible("第一代表队蓝色分队\n对 第二代表队红色分队")
end

launch()
cases[id]()
if perm=="file" then
    -- 通过同一按钮写两次，再丢掉最新快照的一部分；重开必须选旧副本。
    local actions={packing="添加",habit="添加习惯",loanbook="登记借出",tournament="加入队伍"}
    local function add(s)
        if id=="packing" then input(1,s);input(2,"1")
        elseif id=="habit" or id=="tournament" then input(2,s)
        else input(1,s);input(2,"张");input(3,"2025-12-31") end
        tap(actions[id])
    end
    disk={};launch();add("记录甲");add("记录乙")
    local prior=newest
    assert(disk[prior] and disk[dir.."state1.dat"] and disk[dir.."state2.dat"])
    disk[prior]=disk[prior]:sub(1,-4)
    launch();toast("恢复");visible("记录甲");assert(not shows("记录乙"))
    for _,kind in ipairs({"short","verify"}) do
        fault=kind;local before=writes;add("记录丙");assert(writes==before+1);toast("保存未确认")
        add("记录丁");assert(writes==before+1)
        fault=nil;launch();visible("记录甲");assert(not shows("记录丙"))
    end
    add("记录戊");launch()
    fault="unreadable";launch();visible("读取失败");fault=nil
    disk[dir.."state1.dat"],disk[dir.."state2.dat"]="bad","bad"
    launch();visible("存档损坏");assert(not state.buttons[actions[id]])
    directory_missing=true;launch();visible("数据目录不可用")
end
print("PASS "..id)
