-- SPDX-License-Identifier: 0BSD
-- Resort Map View Tweaks: its options in the game's Settings > Interface.
-- They work like the game's own: Apply saves them, to the INI, and leaving without it drops
-- them. The mod's DLL reads the INI again before the Resort Map is built.

local VERSION = "1.9.1"
local PREFIX = "[ResortMapViewTweaks.UI] "
local LOG_NAME = "ResortMapViewTweaks_UI.log"
local INTERVAL_MS = 100   -- how often the settings menu is checked for a change of preset
local TICKS_PER_CHECK = 5 -- everything else is checked on every 5th of those, so every 500 ms

local definitions = {
    { key="preset", label="Resort map preset", values={"Painted Map", "Default", "Custom"}, default="Painted Map" },
    { key="lines", label="Bowl style", values={"Dashed", "Solid", "Hidden", "Soft shaded", "Hatched"}, default="Hatched" },
    { key="dash_length", label="Dash length", values={}, default="7" },
    { key="gap_length", label="Dash spacing", values={}, default="15" },
    { key="bowl_area_colour", label="Bowl area colour", values={"Lemon", "Sand", "Violet", "Pink", "Teal", "White", "Match difficulty"}, default="Lemon" },
    { key="trail_name_text", label="Bowl name label style", values={"Default", "Inverted", "Box"}, default="Default" },
    { key="trail_name_position", label="Trail name position", values={"Default", "Along trail", "Curved"}, default="Curved" },
    { key="trail_name_colour", label="Trail name colour", values={"Default", "Match trail"}, default="Match trail" },
    { key="trail_markers", label="Trail markers", values={"Default", "Arrows", "None"}, default="Arrows" },
    { key="night_skiing", label="Night skiing trails", values={"Default", "Glow"}, default="Glow" },
    { key="ungroomed_trails", label="Ungroomed trails", values={"Default", "Dotted"}, default="Default" },
    { key="lift_name_position", label="Lift name position", values={"Default", "Along lift"}, default="Along lift" },
    { key="last_lift_times", label="Last lift time", values={"Default", "Shown"}, default="Shown" },
    { key="hub_facilities", label="Hub facility symbols", values={"Default", "Shown"}, default="Shown" },
    { key="easiest_way_down", label="Easiest way down", values={"Default", "Shown"}, default="Shown" },
    { key="covered_lines", label="Lines behind hills", values={"Default", "Hidden"}, default="Hidden" },
    { key="map_look", label="Map look", values={"Default", "Bright", "Painted"}, default="Painted" },
}
local LENGTH_RANGES={dash_length={3,30},gap_length={4,60}} -- as in the DLL
-- Some options only matter for certain bowl styles, and are disabled with the others.
local NEEDED_STYLES={
    dash_length={Dashed=true},
    gap_length={Dashed=true},
    bowl_area_colour={["Soft shaded"]=true,Hatched=true},
}
local allowed = {}   -- the values of each option
local spelling = {}  -- the same by how the INI has them, in lower case
local committed = {} -- what is saved
for _, def in ipairs(definitions) do
    local range=LENGTH_RANGES[def.key]
    if range then
        for n=range[1],range[2] do def.values[#def.values+1]=tostring(n) end
    end
    allowed[def.key] = {}
    spelling[def.key] = {}
    for _, value in ipairs(def.values) do
        allowed[def.key][value] = true
        spelling[def.key][value:lower()] = value
    end
    committed[def.key] = def.default
end
spelling.trail_name_text.yellow = "Default" -- another name for it

local installed = {}     -- the options in each panel of the game, by the panel's name
local sessions = {}      -- what is chosen but not saved in each menu, by the menu's name
local pending_apply = {} -- what the game's Apply is about to save, likewise
local active_panel_key = nil

local function copy_values(value)
    local result = {}
    for _, def in ipairs(definitions) do result[def.key] = value[def.key] end
    return result
end
local function equal_values(a,b)
    for _, def in ipairs(definitions) do
        if a[def.key] ~= b[def.key] then return false end
    end
    return true
end
local function describe(value)
    if not value then return "<nil>" end
    local items = {}
    for _, def in ipairs(definitions) do
        items[#items+1] = def.key .. "=" .. tostring(value[def.key])
    end
    return table.concat(items, " ")
end

-- Objects of the game --------------------------------------------------------------------
-- They can be gone at any time, which these answer with nil.
local function safe(fn)
    local ok, result = pcall(fn)
    if ok then return result end
    return nil
end
local function valid(obj)
    return obj ~= nil and safe(function() return obj:IsValid() end) == true
end
local function obj_name(obj)
    if not valid(obj) then return "<invalid>" end
    return safe(function() return obj:GetFName():ToString() end) or "<unnamed>"
end
local function class_name(obj)
    return obj_name(safe(function() return obj:GetClass() end))
end
local function full_name(obj)
    return valid(obj) and (safe(function() return obj:GetFullName() end) or obj_name(obj)) or "<invalid>"
end
local function property(obj,key)
    if not valid(obj) then return nil end
    return safe(function() return obj:GetPropertyValue(key) end)
end
local function parent(obj)
    local p = valid(obj) and safe(function() return obj:GetParent() end) or nil
    return valid(p) and p or nil
end
local function same(a,b)
    local function address(obj)
        return valid(obj) and safe(function() return obj:GetAddress() end) or nil
    end
    local x=address(a)
    return x~=nil and x==address(b)
end
local function child_count(panel)
    return safe(function() return panel:GetChildrenCount() end) or 0
end
local function child_at(panel,i)
    return safe(function() return panel:GetChildAt(i) end)
end
-- The position of a child in a panel, from 0 on; -1 if it is not there.
local function child_index(panel,child)
    for i=0,child_count(panel)-1 do
        if same(child_at(panel,i),child) then return i end
    end
    return -1
end

-- The log and the INI --------------------------------------------------------------------
local debug_enabled = false
local CONFIG_PATH, CONFIG_SOURCE
-- Without debug only problems are reported, to the console of UE4SS.
local function report(message)
    if debug_enabled or message:match("^INI_SAVE_FAILED:") or message:match("^MONITOR_ERROR:")
        or message:match("^NO_INSERT:") then print(PREFIX .. message .. "\n") end
    if debug_enabled and CONFIG_PATH and io and io.open then
        local dir=CONFIG_PATH:match("^(.+/)[^/]+$")
        local f = dir and safe(function() return io.open(dir .. "logs/" .. LOG_NAME, "a") end) or nil
        if f then safe(function() f:write(message,"\n"); f:close() end) end
    end
end
-- The INI is in the mod's folder, which is found from the path of this script. UE4SS gives
-- that as an absolute or a relative path, in upper or lower case.
local function find_ini()
    local source=safe(function() return debug.getinfo(1,"S").source end)
    if type(source)~="string" or source:sub(1,1)~="@" then
        return nil, "Lua source path is unavailable: "..tostring(source)
    end
    local script=source:sub(2):gsub("\\","/")
    local suffix="/scripts/main.lua"
    local folder=script:sub(1,-#suffix-1)
    local name=(folder:match("([^/]+)$") or ""):lower()
    if script:lower():sub(-#suffix)~=suffix
        or (name~="resortmapbowltweaks" and name~="resortmapviewtweaks") then
        return nil, "Unexpected Lua source location: "..script
    end
    return folder.."/ResortMapViewTweaks.ini", script
end
CONFIG_PATH, CONFIG_SOURCE=find_ini()

local function trimmed(value)
    return tostring(value):match("^%s*(.-)%s*$")
end
-- Reads the INI by the same rules as the DLL: ';' starts a comment anywhere on a line, '#'
-- only at its start, as colours have one. Entries count before any section and in
-- [ResortMap], and the last one of several.
local function ini_entries(body)
    local entries={}
    local in_section=true
    for line in (body.."\n"):gmatch("([^\n]*)\n") do
        line=trimmed((line:gsub("\r$","")):match("^([^;]*)"))
        if line~="" and line:sub(1,1)~="#" then
            local section=line:match("^%[([^%]]+)%]$")
            if section then
                in_section=trimmed(section):lower()=="resortmap"
            elseif in_section then
                local key,value=line:match("^([%w_]+)%s*=%s*(.-)$")
                if key then entries[key:lower()]=trimmed(value):lower() end
            end
        end
    end
    return entries
end
-- The menu's value for one in the INI; nil if that is not valid.
local function menu_value(key,value)
    local range=LENGTH_RANGES[key]
    if range then
        -- The INI can have any number in the range, the menu shows the nearest whole one.
        local n=tonumber(value)
        if not n or not (n>=range[1] and n<=range[2]) then return nil end
        value=string.format("%d",math.floor(n+0.5))
    end
    return value and spelling[key][value]
end
local function read_ini_text()
    if not CONFIG_PATH then return nil, CONFIG_SOURCE or "INI path unavailable" end
    if not io or type(io.open)~="function" then return nil,"Lua file I/O unavailable" end
    local f,err=io.open(CONFIG_PATH,"rb")
    if not f then return nil,err or "INI not found" end
    local body=f:read("*a")
    f:close()
    if type(body)~="string" then return nil,"INI read failed" end
    if #body>262144 then return nil,"INI exceeds 256 KiB safety limit" end
    return body
end
local function parse_ini_values(entries)
    local result={}
    local changed=false
    for _,def in ipairs(definitions) do
        result[def.key]=menu_value(def.key,entries[def.key]) or def.default
        changed=changed or result[def.key]~=def.default
    end
    -- As in the DLL, an INI without a preset counts as Custom if any of its options differs
    -- from the standard value.
    if changed and not menu_value("preset",entries.preset) then result.preset="Custom" end
    return result
end
-- Changes the options in the text of an INI. Everything else in it stays as it is.
local function update_ini_text(body,values)
    local newline=body:find("\r\n",1,true) and "\r\n" or "\n"
    local ends_with_newline=body:sub(-1)=="\n"
    local lines={}
    for line in (body.."\n"):gmatch("([^\n]*)\n") do
        lines[#lines+1]=line:gsub("\r$","")
    end
    if ends_with_newline then table.remove(lines) end
    local in_section,found_section=false,false
    local seen,insert_pos={},nil
    for i,line in ipairs(lines) do
        local section=line:match("^%s*%[([^%]]+)%]%s*$")
        if section then
            if in_section and not insert_pos then insert_pos=i end
            in_section=trimmed(section):lower()=="resortmap"
            if in_section then found_section=true; insert_pos=nil end
        elseif in_section then
            local indent,key=line:match("^(%s*)([%w_]+)%s*=")
            key=key and key:lower()
            if key and allowed[key] then
                if not seen[key] then
                    lines[i]=indent..key.." = "..values[key]:lower()
                    seen[key]=true
                else
                    -- The last of several would count.
                    lines[i]="; Duplicate "..key.." assignment retired by Settings UI"
                end
            end
        end
    end
    if not found_section then
        if #lines>0 and lines[#lines]~="" then lines[#lines+1]="" end
        lines[#lines+1]="[ResortMap]"
        insert_pos=nil
    end
    insert_pos=insert_pos or #lines+1
    for _,def in ipairs(definitions) do
        if not seen[def.key] then
            table.insert(lines,insert_pos,def.key.." = "..values[def.key]:lower())
            insert_pos=insert_pos+1
        end
    end
    return table.concat(lines,newline)..(ends_with_newline and newline or "\n")
end
local function save_ini_values(values)
    local old,err=read_ini_text()
    if not old then return false,"Cannot read existing INI: "..tostring(err) end
    local updated=update_ini_text(old,values)
    if updated==old then return true,"unchanged" end
    local temp=CONFIG_PATH..".ui-pending.tmp"
    local backup=CONFIG_PATH..".bak"
    local f,open_err=io.open(temp,"wb")
    if not f then return false,"Cannot create temporary INI: "..tostring(open_err) end
    local ok,write_err=f:write(updated)
    local closed,close_err=f:close()
    if not ok or not closed then
        os.remove(temp)
        return false,"Temporary INI write failed: "..tostring(write_err or close_err)
    end
    -- Renaming does not replace a file on Windows, so the INI becomes the backup first. That
    -- stays, as a copy from before the last Apply.
    os.remove(backup)
    local moved,move_err=os.rename(CONFIG_PATH,backup)
    if not moved then
        os.remove(temp)
        return false,"INI backup rename failed: "..tostring(move_err)
    end
    local promoted,promote_err=os.rename(temp,CONFIG_PATH)
    if not promoted then
        local restored,restore_err=os.rename(backup,CONFIG_PATH)
        os.remove(temp)
        return false,"INI promotion failed: "..tostring(promote_err)
            .."; backup_restored="..tostring(restored)
            .."; restore_error="..tostring(restore_err)
    end
    return true,"saved"
end
-- Without an INI the standard values count; the DLL writes one.
local function initialise_from_ini()
    local raw,err=read_ini_text()
    local entries=raw and ini_entries(raw) or {}
    debug_enabled=entries.debug=="true" or entries.debug=="1" or entries.debug=="yes"
    if raw then committed=parse_ini_values(entries) end
    report("INI_LOAD: script="..tostring(CONFIG_SOURCE).." file="..tostring(CONFIG_PATH)
        .." error="..tostring(err).." values="..describe(committed))
end
initialise_from_ini()

-- The game's settings menu ----------------------------------------------------------------
local function find_all_panels()
    local result = safe(function() return FindAllOf("InterfaceSettingsPanel") end)
    return type(result)=="table" and result or {}
end
-- The game tells when it creates a panel. Searching for them goes through all of its
-- objects: that is for those that are there already, or if it does not tell.
local known_panels={}
local panel_notifications=false
local function remember_panel(panel)
    if not valid(panel) then return end
    for _,known in ipairs(known_panels) do
        if same(known,panel) then return end
    end
    known_panels[#known_panels+1]=panel
end
local function watch_panels()
    if type(NotifyOnNewObject)=="function" then
        panel_notifications=pcall(function()
            NotifyOnNewObject("/Script/SkiResortSimulator.InterfaceSettingsPanel",
                function(panel) remember_panel(panel) end)
        end)
    end
    for _,panel in ipairs(find_all_panels()) do remember_panel(panel) end
    report("PANEL_WATCH: notifications="..tostring(panel_notifications)
        .." existing="..#known_panels)
end
local function current_panels()
    if not panel_notifications then return find_all_panels() end
    for i=#known_panels,1,-1 do
        if not valid(known_panels[i]) then table.remove(known_panels,i) end
    end
    return known_panels
end
local function owning_menu(panel)
    local node = panel
    for _=1,12 do
        if not valid(node) then break end
        if class_name(node)=="SettingsMenuWidget" then return node end
        node = safe(function() return node:GetOuter() end)
    end
    return nil
end
-- The list that a selector of the game is in; nil if it is not in there.
local function list_of(selector)
    local node = parent(selector)
    for _=1,10 do
        if not node or obj_name(node)=="InterfaceContentVBox" then return node end
        node = parent(node)
    end
    return nil
end
-- The row of the list that a selector is in, and its position; nil and -1 without one.
local function row_of(selector,list)
    local node = selector
    for _=1,10 do
        local above = parent(node)
        if not above then break end
        if same(above,list) then return node,child_index(list,node) end
        node = above
    end
    return nil,-1
end
-- The panel to add the options to: of the menu on the screen, or of the newest one if the
-- game does not say. The game's selector for the trail rating style shows where.
local function find_active_panel()
    local best
    for _,panel in ipairs(current_panels()) do
        local native = property(panel,"TrailRatingStyleCombo")
        local list = list_of(native)
        local count = list and child_count(list) or 0
        local menu = count>=1 and count<100 and owning_menu(panel) or nil
        if menu then
            local on_screen = safe(function() return menu:IsInViewport() end)
            local priority = on_screen == true and 100 or on_screen == false and 0 or 10
            if safe(function() return panel:IsVisible() end)==true then priority=priority+1 end
            if not best or priority>=best.priority then
                best = {panel=panel, list=list, native=native, menu=menu,
                    on_screen=on_screen, priority=priority}
            end
        end
    end
    return best and best.on_screen~=false and best or nil
end
local function open_session(menu,key)
    local session=sessions[key]
    if not session or session.closed then
        session={menu=menu, draft=copy_values(committed), closed=false, enable_attempts=0}
        sessions[key]=session
        report("SESSION_OPEN: menu=" .. key .. " values=" .. describe(session.draft))
    end
    return session
end
local function attached(rec)
    return valid(rec.panel) and valid(rec.container) and parent(rec.container)~=nil
end
local function record_for_menu(key)
    for _,rec in pairs(installed) do
        if rec.menu_key==key and attached(rec) then return rec end
    end
    return nil
end
local function active_record()
    local rec=active_panel_key and installed[active_panel_key] or nil
    if not rec or not attached(rec) or not valid(rec.menu) then return nil end
    if safe(function() return rec.menu:IsInViewport() end)==false then return nil end
    return rec
end

-- A row for an option ----------------------------------------------------------------------
-- It is made of the same widgets as the game's rows, and copies their look from one of them.
local function uclass(name)
    return safe(function() return StaticFindObject("/Script/UMG."..name) end)
end
local function construct(cls,outer)
    if not valid(cls) or not valid(outer) then return nil end
    local obj=safe(function() return StaticConstructObject(cls,outer,0) end)
    return valid(obj) and obj or nil
end
local function selected(choice)
    if not valid(choice) then return nil end
    local raw=safe(function() return choice:GetSelectedOption() end)
    if type(raw)=="string" then return raw end
    return safe(function() return raw:ToString() end)
end
-- What one of the two does not have is left out. Returns how many were copied.
local function copy_props(dst,src,props)
    local copied=0
    if not valid(dst) or not valid(src) then return 0 end
    for _,name in ipairs(props) do
        local value=property(src,name)
        if value~=nil and pcall(function() dst:SetPropertyValue(name,value) end) then copied=copied+1 end
    end
    return copied
end
local SIZE_PROPS={"WidthOverride","HeightOverride","MinDesiredWidth","MinDesiredHeight","MaxDesiredWidth",
    "MaxDesiredHeight","bOverride_WidthOverride","bOverride_HeightOverride","bOverride_MinDesiredWidth",
    "bOverride_MinDesiredHeight","bOverride_MaxDesiredWidth","bOverride_MaxDesiredHeight"}
local ROW_PROPS={
    border={"Brush","BrushColor","Padding","ContentColorAndOpacity"},
    label={"Font","ColorAndOpacity","ShadowOffset","ShadowColorAndOpacity","Justification","AutoWrapText"},
    label_size=SIZE_PROPS,
    choice_size=SIZE_PROPS,
}
local SELECTOR_PROPS={"WidgetStyle","ItemStyle","ScrollBarStyle","ForegroundColor","ContentPadding",
    "HasDownArrow","MaxListHeight","ColorAndOpacity","RenderOpacity","EnableGamepadNavigationMode"}
local function copy_slot(dst,src)
    return copy_props(property(dst,"Slot"),property(src,"Slot"),
        {"Padding","Size","HorizontalAlignment","VerticalAlignment"})
end
-- The widgets of one of the game's rows; nil if it is built in another way.
local function reference_parts(native,list)
    local size=parent(native)
    local horizontal=parent(size)
    local border=parent(horizontal)
    if not border or not same(parent(border),list) then return nil end
    local label_size=child_at(horizontal,0)
    return {border=border,label_size=label_size,choice_size=size,choice=native,
        label=valid(label_size) and child_at(label_size,0) or nil}
end
-- The game styles its selectors, blue on the title screen and gold in a resort, with a
-- function that only the DLL can call. Returns whether it did, and how it went.
local function style_selector(choice,reference)
    local bridge=rawget(_G,"ResortMapViewTweaks_StyleSpinner")
    if type(bridge)~="function" then return false,"bridge_unavailable" end
    local own=safe(function() return choice:GetAddress() end)
    local other=reference and safe(function() return reference.choice:GetAddress() end)
    if type(own)~="number" or type(other)~="number" then return false,"no_reference" end
    local ok,result=pcall(bridge,own,other)
    if not ok then return false,"bridge_error: "..tostring(result) end
    return result==true, result==true and "native_helper" or "native_rejected"
end
local function new_row(tree,selector_class,reference,def,value)
    local function make(name) return construct(uclass(name),tree) end
    local part={last_value=value, border=make("Border"), horizontal=make("HorizontalBox"),
        label_size=make("SizeBox"), choice_size=make("SizeBox"), label=make("TextBlock"),
        choice=construct(selector_class,tree) or make("ComboBoxString")}
    if not (part.border and part.horizontal and part.label_size and part.choice_size
        and part.label and part.choice) then return nil,"construction_failed" end
    local styled,style=style_selector(part.choice,reference)
    part.style,part.copied=style,0
    if not styled and reference then
        part.copied=copy_props(part.choice,reference.choice,SELECTOR_PROPS)
    end
    local ok,err=pcall(function()
        part.label:SetText(FText(def.label))
        for _,option in ipairs(def.values) do part.choice:AddOption(option) end
        part.choice:SetSelectedOption(value)
        part.border:AddChild(part.horizontal)
        part.horizontal:AddChildToHorizontalBox(part.label_size)
        part.horizontal:AddChildToHorizontalBox(part.choice_size)
        part.label_size:AddChild(part.label)
        part.choice_size:AddChild(part.choice)
    end)
    if not ok then return nil,"populate_failed: "..tostring(err) end
    if reference then
        for name,props in pairs(ROW_PROPS) do
            part.copied=part.copied+copy_props(part[name],reference[name],props)
        end
        -- The slots say how the row's width is shared out.
        part.copied=part.copied+copy_slot(part.label_size,reference.label_size)
            +copy_slot(part.choice_size,reference.choice_size)
    end
    return part
end

-- What the options show ----------------------------------------------------------------------
local function update_needed_options(rec,lines)
    for id,styles in pairs(NEEDED_STYLES) do
        local part=rec.parts[id]
        if part and valid(part.choice) then
            safe(function() part.choice:SetIsEnabled(styles[lines]==true) end)
        end
    end
end
-- The options only show with the Custom preset. The others leave them out of account but
-- keep their values, so that Custom comes back as it was.
local VISIBLE,COLLAPSED=0,1
local function update_shown_options(rec,preset)
    local shown=preset=="Custom"
    if rec.options_shown==shown then return end
    local done=true
    for key,part in pairs(rec.parts) do
        if key~="preset" and valid(part.border) then
            done=pcall(function()
                part.border:SetVisibility(shown and VISIBLE or COLLAPSED)
            end) and done
        end
    end
    if done then rec.options_shown=shown end
    report("OPTIONS: preset="..tostring(preset).." shown="..tostring(shown).." ok="..tostring(done))
end
local function show_values(rec,values)
    if not rec then return end
    for _,def in ipairs(definitions) do
        local part=rec.parts[def.key]
        if valid(part.choice) then
            safe(function() part.choice:SetSelectedOption(values[def.key]) end)
            part.last_value=values[def.key]
        end
    end
    update_needed_options(rec,values.lines)
    update_shown_options(rec,values.preset)
end
-- The game's rows tell their panel about a change, which marks the menu as changed: Apply
-- does nothing without that, and Back does not ask about unsaved settings.
local SELECT_INFO_MOUSE_CLICK=2
local function mark_menu_changed(rec,value,source)
    local ok,err=pcall(function()
        rec.panel:HandleAnyComboChanged(value,SELECT_INFO_MOUSE_CLICK)
    end)
    report("NATIVE_DIRTY: source="..source.." menu="..rec.menu_key
        .." ok="..tostring(ok)..(ok and "" or " error="..tostring(err)))
    return ok
end
-- If that did not work, the button can at least be used.
local function enable_apply(rec,session,source)
    if session.closed or equal_values(session.draft,committed) then return end
    local button=property(rec.menu,"ApplyButton")
    if not valid(button) or safe(function() return button:GetIsEnabled() end)~=false then return end
    local ok,err=pcall(function() button:SetIsEnabled(true) end)
    session.enable_attempts=session.enable_attempts+1
    if session.enable_attempts<=5 or session.enable_attempts%20==0 then
        report("APPLY_ENABLE: source="..source.." menu="..rec.menu_key
            .." attempts="..session.enable_attempts..(ok and "" or " error="..tostring(err)))
    end
end
-- Takes over what the player has chosen since the last time.
local function capture(rec,source)
    if not rec or not attached(rec) then return end
    local session=open_session(rec.menu,rec.menu_key)
    local changed_value=nil
    for _,def in ipairs(definitions) do
        local part=rec.parts[def.key]
        local value=selected(part.choice)
        if allowed[def.key][value] and value~=part.last_value then
            part.last_value=value
            if session.draft[def.key]~=value then
                report("CHANGED: source="..source.." menu="..rec.menu_key.." setting="..def.key
                    .." from="..tostring(session.draft[def.key]).." to="..value)
                session.draft[def.key]=value
                changed_value=value
            end
        end
    end
    if changed_value then
        update_needed_options(rec,session.draft.lines)
        update_shown_options(rec,session.draft.preset)
        session.native_dirty=mark_menu_changed(rec,changed_value,source) or session.native_dirty
    end
    if not session.native_dirty then enable_apply(rec,session,source) end
end

-- Saving and dropping changes ------------------------------------------------------------------
local function discard(key,reason)
    local session=sessions[key]
    if not session or session.closed then return end
    report("DISCARD: source="..reason.." menu="..key.." dropped="..describe(session.draft))
    session.draft=copy_values(committed)
    session.closed=true
    session.native_dirty=false
    show_values(record_for_menu(key),committed)
end
local function commit(key,values,source)
    if not equal_values(committed,values) then
        local written,status=save_ini_values(values)
        if not written then
            report("INI_SAVE_FAILED: menu="..key.." reason="..tostring(status)
                .." committed_unchanged="..describe(committed))
            local session=sessions[key]
            if session then
                session.draft=copy_values(committed)
                show_values(record_for_menu(key),committed)
            end
            return
        end
        report("INI_SAVE: menu="..key.." result="..tostring(status))
    end
    committed=copy_values(values)
    for k,session in pairs(sessions) do
        session.draft=copy_values(committed)
        session.closed=k~=key
        session.native_dirty=false
        show_values(record_for_menu(k),committed)
    end
    report("APPLY: source="..source.." menu="..key.." saved="..describe(committed))
end
-- Once the game has applied its settings, its Apply button is disabled and a note shows for
-- two seconds. If they were dropped, the button is disabled without the note. While there
-- are changes the button is enabled.
local VISIBLE_STATES={[0]=true,[3]=true,[4]=true}
local function menu_state(menu)
    local button,note=property(menu,"ApplyButton"),property(menu,"ToastNote")
    return safe(function() return button:GetIsEnabled() end),
        VISIBLE_STATES[safe(function() return note:GetVisibility() end)]==true
end
-- What became of the changes when the question about unsaved settings was answered, or when
-- the menu closed (`closing`). "Apply & Exit" is not a click on Apply, so the menu shows it.
local function resolve_outcome(key,source,closing)
    local session=sessions[key]
    if not session or session.closed then return end
    local can_apply,note=menu_state(session.menu)
    if can_apply==true and not closing then
        report("KEEP_EDITING: source="..source.." menu="..key)
    elseif can_apply==false and note then
        commit(key,copy_values(session.draft),source)
        if closing then session.closed=true end
    else
        discard(key,source)
    end
end

-- What the player clicks in the menu -------------------------------------------------------------
local function menu_of(context)
    local menu=safe(function() return context:get() end)
    if valid(menu) then return menu,full_name(menu) end
    return nil,nil
end
local function on_apply_pre(context)
    local _,key=menu_of(context)
    local rec=key and record_for_menu(key)
    if not rec then return end
    capture(rec,"apply_pre")
    local session=sessions[key]
    if session and not session.closed then pending_apply[key]=copy_values(session.draft) end
end
local function on_apply_post(context)
    local _,key=menu_of(context)
    local values=key and pending_apply[key]
    if not values then return end
    pending_apply[key]=nil
    commit(key,values,"apply_button")
end
local function on_back_pre(context)
    local menu,key=menu_of(context)
    if not key or pending_apply[key] then return end
    -- First take over what was chosen just before, so that the game knows of a change.
    capture(record_for_menu(key),"back_pre")
    -- With changes the game asks about them instead of closing the menu.
    if menu_state(menu)==true then return end
    discard(key,"back_button")
end
local function on_confirm_pre(context)
    local _,key=menu_of(context)
    if key then capture(record_for_menu(key),"unsaved_prompt") end
end
local function on_confirm_post(context)
    local _,key=menu_of(context)
    if key then resolve_outcome(key,"unsaved_prompt",false) end
end
local MENU_PATH="/Script/SkiResortSimulator.SettingsMenuWidget:"
local CONFIRM_PATH="/Script/SkiResortSimulator.MenuScreenWidget:HandleConfirmButton"
local hooks={
    {path=MENU_PATH.."OnApplyClicked", pre=on_apply_pre, post=on_apply_post},
    {path=MENU_PATH.."OnBackButtonClicked", pre=on_back_pre},
    -- The answers about unsaved settings: Keep Editing, Discard and Apply & Exit.
    {path=CONFIRM_PATH.."0", pre=on_confirm_pre, post=on_confirm_post},
    {path=CONFIRM_PATH.."1", pre=on_confirm_pre, post=on_confirm_post},
    {path=CONFIRM_PATH.."2", pre=on_confirm_pre, post=on_confirm_post},
}
local hook_attempts=0
local function install_hooks()
    if type(RegisterHook)~="function" or hook_attempts>=3 then return end
    hook_attempts=hook_attempts+1
    for _,hook in ipairs(hooks) do
        if not hook.ready then
            local ok,id=pcall(function()
                if hook.post then return RegisterHook(hook.path,hook.pre,hook.post) end
                return RegisterHook(hook.path,hook.pre)
            end)
            hook.ready=ok and id~=nil
            report("HOOK: "..hook.path.." ready="..tostring(hook.ready).." attempt="..hook_attempts)
        end
    end
end

-- Adding the options to the menu -------------------------------------------------------------------
local ticks=0 -- of 500 ms
local function attach_rows()
    local found=find_active_panel()
    if not found then return end
    install_hooks() -- those that were not there yet when the game started
    local panel,list,native,menu=found.panel,found.list,found.native,found.menu
    local key,menu_key=full_name(panel),full_name(menu)
    local existing=installed[key]
    if existing and valid(existing.container) and same(parent(existing.container),list) then
        local reopened=sessions[menu_key] and sessions[menu_key].closed
        local session=open_session(menu,menu_key)
        if reopened then show_values(existing,session.draft) end
        active_panel_key=key
        return
    end
    local tree=property(panel,"WidgetTree")
    local container=construct(uclass("VerticalBox"),tree)
    if not container then return report("NO_INSERT: cannot construct container") end
    local session=open_session(menu,menu_key)
    local selector_class=safe(function() return native:GetClass() end)
    local reference=reference_parts(native,list)
    local parts,copied,style={},0,"none"
    for _,def in ipairs(definitions) do
        local part,err=new_row(tree,selector_class,reference,def,session.draft[def.key])
        if not part then return report("NO_INSERT: row="..def.key.." error="..tostring(err)) end
        local ok=pcall(function() container:AddChildToVerticalBox(part.border) end)
        if not ok or not same(parent(part.border),container) then
            return report("NO_INSERT: cannot attach row="..def.key)
        end
        if reference then copied=copied+copy_slot(part.border,reference.border) end
        copied=copied+part.copied
        style=part.style
        parts[def.key]=part
    end
    local ok,err=pcall(function() list:AddChildToVerticalBox(container) end)
    if not ok or not same(parent(container),list) then
        return report("NO_INSERT: cannot attach settings group: "..tostring(err))
    end
    if reference then copied=copied+copy_slot(container,reference.border) end
    local rec={panel=panel,menu=menu,menu_key=menu_key,list=list,native=native,
        container=container,parts=parts,inserted_tick=ticks}
    installed[key]=rec
    active_panel_key=key
    show_values(rec,session.draft)
    report("ROWS_ATTACHED: panel="..key.." selector="..class_name(native).." style="..tostring(style)
        .." properties_copied="..copied.." values="..describe(session.draft))
end
-- Moves the options from the end of the list to below the trail rating style. A list only
-- takes rows at its end, so those in between are taken out and added again after them; their
-- layout belongs to the place in the list and is copied over.
local function place_rows(rec)
    rec.position_attempted=true
    local list=rec.list
    local row,index=row_of(rec.native,list)
    local own=child_index(list,rec.container)
    if not row or index<0 or own<=index+1 or child_count(list)>100 then
        return report("PLACE_SKIP: trail_rating="..index.." options="..own)
    end
    local between={}
    for i=index+1,own-1 do
        local child=child_at(list,i)
        if not valid(child) then return report("PLACE_SKIP: row "..i.." is not valid") end
        between[#between+1]={child=child,slot=property(child,"Slot")}
    end
    for i=#between,1,-1 do
        local ok,result=pcall(function() return list:RemoveChild(between[i].child) end)
        if not ok or result==false then
            report("PLACE_FAILED: cannot remove row "..index+i.." error="..tostring(result))
            for j=i+1,#between do
                safe(function() list:AddChildToVerticalBox(between[j].child) end)
            end
            return
        end
    end
    for _,item in ipairs(between) do
        local slot=safe(function() return list:AddChildToVerticalBox(item.child) end)
        if not valid(slot) then return report("PLACE_FAILED: cannot add "..full_name(item.child)) end
        copy_props(slot,item.slot,{"Padding","Size","HorizontalAlignment","VerticalAlignment"})
    end
    report("PLACED: menu="..rec.menu_key.." below_trail_rating="
        ..tostring(child_index(list,rec.container)==index+1).." rows_moved="..#between)
end

local timer_calls=0
local function monitor_tick()
    timer_calls=timer_calls+1
    local rec=active_record()
    if timer_calls%TICKS_PER_CHECK~=0 then
        local part=rec and rec.parts.preset
        if part and selected(part.choice)~=part.last_value then capture(rec,"preset") end
        return
    end
    ticks=ticks+1
    if rec then
        capture(rec,"monitor")
        if not rec.position_attempted and ticks>rec.inserted_tick then place_rows(rec) end
    elseif active_panel_key then
        local previous=installed[active_panel_key]
        if previous and valid(previous.menu)
            and safe(function() return previous.menu:IsInViewport() end)==false then
            if not pending_apply[previous.menu_key] then
                resolve_outcome(previous.menu_key,"menu_closed",true)
            end
            active_panel_key=nil
        end
    end
    if not rec and ticks%3==0 then attach_rows() end
    if ticks%12==0 then -- forget what the game has removed
        for k,entry in pairs(installed) do
            if not valid(entry.panel) or not valid(entry.container) then
                installed[k]=nil
                if active_panel_key==k then active_panel_key=nil end
            end
        end
        for k,entry in pairs(sessions) do
            if not valid(entry.menu) then sessions[k]=nil;pending_apply[k]=nil end
        end
    end
end
local function start_monitor()
    local function tick()
        local ok,err=pcall(monitor_tick)
        if not ok then report("MONITOR_ERROR: "..tostring(err)) end
    end
    local timer="none"
    if type(LoopInGameThreadWithDelay)=="function"
        and pcall(function() LoopInGameThreadWithDelay(INTERVAL_MS,tick) end) then
        timer="game_thread_timer"
    elseif type(LoopAsync)=="function" and pcall(function()
            LoopAsync(INTERVAL_MS,function()
                ExecuteInGameThread(tick)
                return false
            end)
        end) then
        timer="async_dispatch"
    end
    report("MONITOR: timer="..timer.." interval_ms="..INTERVAL_MS)
end

print(PREFIX .. "v" .. VERSION .. " Settings UI loading\n")
report("Version " .. VERSION)
install_hooks()
watch_panels()
start_monitor()
