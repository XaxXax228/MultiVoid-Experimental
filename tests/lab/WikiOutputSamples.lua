-- Native event output checks for disposable Lab peers.
local helpers = require("UEHelpers")
local role = os.getenv("VOTVCOOP_LAB_WIKI_OUTPUT_SAMPLES_ROLE")
local command = os.getenv("VOTVCOOP_LAB_WIKI_OUTPUT_SAMPLES_COMMAND")
if (role ~= "Host" and role ~= "Client") or not command then return end

local applied, lastError = {}, ""
local queued, finished, sequence, peakSpawners = false, false, 0, 0

local function live(object)
    return object and object:IsValid() and helpers.GetKismetSystemLibrary():IsValid(object)
end

local function actors(class, world)
    local result = {}
    local worldAddress = world:GetAddress()
    for _, actor in ipairs(FindAllOf(class) or {}) do
        if live(actor) and actor:GetWorld():GetAddress() == worldAddress then result[#result + 1] = actor end
    end
    table.sort(result, function(left, right) return left:GetFName():ToString() < right:GetFName():ToString() end)
    return result
end

local function spawn(world, path, position)
    LoadAsset(path)
    local name = path:match("([^/]+)$")
    local class = StaticFindObject(path .. "." .. name .. "_C")
    if not live(class) then return nil end
    local actor = world:SpawnActor(class, position, {Pitch=0, Yaw=0, Roll=0})
    return live(actor) and actor or nil
end

local function keys(objects, accept)
    local result, seen = {}, {}
    for _, actor in ipairs(objects) do
        local ok, key = pcall(function() return actor.key:ToString() end)
        if ok and key:match("^[%w_%-]+$") and key ~= "None" and not seen[key] and accept(actor) then
            seen[key] = true
            result[#result + 1] = key
        end
    end
    table.sort(result)
    return #result > 0 and table.concat(result, ",") or "-"
end

local function all() return true end

local function nearby(origin, radius)
    return function(actor)
        local at = actor:K2_GetActorLocation()
        local dx, dy, dz = at.X-origin.X, at.Y-origin.Y, at.Z-origin.Z
        return dx*dx + dy*dy + dz*dz <= radius*radius
    end
end

local function phoneDesk(world)
    for _, desk in ipairs(actors("analogDScreenTest_C", world)) do
        if desk:GetFName():ToString() == "analogDScreenTest_2" then return desk end
    end
end

local controls = {
    mushroom = function(_, world)
        local circle = actors("shroomCircle_C", world)[1]
        if not circle then return false end
        circle:prepareDots()
        circle:spawn()
        return true
    end,
    war = function(_, world)
        -- The day/night controller creates this actor. Its native BeginPlay creates the parties.
        return spawn(world, "/Game/objects/misc/event_fossilBoarWar", {X=0,Y=0,Z=25000}) ~= nil
    end,
    meat = function(_, world)
        local eater = actors("meatEater_C", world)[1]
        if not eater or #actors("prop_carcass_C", world) == 0 then return false end
        -- Advance the existing controller's threshold. ReceiveTick selects and eats the carcass.
        eater.NewVar_0 = 18000
        return true
    end,
    gear = function(_, world)
        local gearer = actors("gearer_C", world)[1]
        if not gearer then return false end
        gearer:gen_gear()
        return true
    end,
    phone = function(_, world)
        local desk = phoneDesk(world)
        if not desk then return false end
        desk:startRinging()
        return true
    end,
}

local function snapshot(case, mode, world)
    if case == "mushroom" then
        local circle = actors("shroomCircle_C", world)[1]
        if not circle then return 0, 0, "-", "-" end
        local eligible = nearby(circle:K2_GetActorLocation(), 2500)
        local visibleSpawners = 0
        for _, actor in ipairs(actors("mushroomSpawner_C", world)) do
            if eligible(actor) then visibleSpawners = visibleSpawners + 1 end
        end
        if mode == "activate" then peakSpawners = math.max(peakSpawners, visibleSpawners) end
        return 1, mode == "activate" and peakSpawners or visibleSpawners, keys(actors("prop_food_mushroom_C", world), eligible),
            keys(actors("dirthole_item_C", world), eligible)
    elseif case == "war" then
        return #actors("fossilhound_C", world), #actors("grayboar_C", world),
            keys(actors("grayboar_C", world), all), "-"
    elseif case == "meat" then
        return #actors("meatEater_C", world), #actors("prop_carcass_C", world),
            keys(actors("prop_carcass_C", world), all), keys(actors("grime_blood2_C", world), function(actor)
                return actor.type == 7
            end)
    elseif case == "gear" then
        local gearer = actors("gearer_C", world)[1]
        if not gearer then return -1, 0, "-", "-" end
        local poses = {}
        gearer.gears:ForEach(function(_, entry)
            local gear = entry:get()
            if not live(gear) then return end
            local p, r = gear:K2_GetComponentLocation(), gear:K2_GetComponentRotation()
            local mesh = live(gear.StaticMesh) and gear.StaticMesh:GetFName():ToString() or "None"
            local function q(v) return math.floor(v+0.5) end
            poses[#poses+1] = string.format("%sT%dT%dT%dT%dT%dT%dT%d",mesh,
                q(p.X),q(p.Y),q(p.Z),q(r.Pitch)%360,q(r.Yaw)%360,q(r.Roll)%360,q(gear.RelativeScale3D.X*100))
        end)
        return #poses, gearer.gears_loop_Cue:IsActive() and 1 or 0, #poses > 0 and table.concat(poses,",") or "-", "-"
    elseif case == "phone" then
        local desk = phoneDesk(world)
        local controller = helpers.GetPlayerController()
        local camera = live(controller) and controller.PlayerCameraManager or nil
        if not desk or not live(camera) or not live(desk.Sphere) or not live(desk.audio_redphone) then
            return -1, 0, "-", "-"
        end
        local at, phone = camera:K2_GetActorLocation(), desk.Sphere:K2_GetComponentLocation()
        local dx, dy, dz = at.X-phone.X, at.Y-phone.Y, at.Z-phone.Z
        local distance = math.floor(math.sqrt(dx*dx+dy*dy+dz*dz))
        return distance, desk.audio_redphone:IsPlaying() and 1 or 0, "-", "-"
    end
end

local function step()
    local file = io.open(command, "r")
    if not file then return end
    local token, mode, case = file:read("*a"):match("^(%x+)%s+(%a+)%s+(%a+)$")
    file:close()
    if mode == "done" then finished = true; return end
    if not token or not controls[case] then return end
    local gm = helpers.GetGameModeBase()
    if not live(gm) or gm:GetClass():GetFName():ToString() ~= "mainGamemode_C" then return end
    local world = gm:GetWorld()
    if mode == "before" and case == "meat" and role == "Host" and not applied.meatPrepared then
        applied.meatPrepared = true
        if #actors("prop_carcass_C", world) == 0 and live(gm.mainPlayer) then
            local at = gm.mainPlayer:K2_GetActorLocation()
            local carcass = spawn(world, "/Game/objects/prop_carcass", {X=at.X+300,Y=at.Y,Z=at.Z+380})
            if carcass and live(carcass.StaticMesh) then carcass.StaticMesh:SetSimulatePhysics(false) end
        end
    elseif mode == "before" and case == "phone" and not applied.phonePrepared then
        local desk = phoneDesk(world)
        if desk and live(desk.Sphere) and live(gm.mainPlayer) then
            applied.phonePrepared = true
            local pawn = gm.mainPlayer
            local at = desk.Sphere:K2_GetComponentLocation()
            -- Beyond the native 350-unit stop radius in both test worlds.
            pawn.CharacterMovement:StopMovementImmediately()
            pawn.CharacterMovement:SetMovementMode(5, 0)
            pawn:K2_SetActorLocation({X=at.X+475,Y=at.Y,Z=at.Z+20}, false, {}, true)
        end
    elseif mode == "activate" and role == "Host" and applied[case] == nil then
        applied[case] = false
        applied[case] = controls[case](gm, world)
    elseif case == "gear" and (mode == "guestclear" or mode == "hostclear")
            and ((mode == "hostclear") == (role == "Host")) and not applied[mode] then
        local actor = actors("gearer_C", world)[1]
        if actor then
            local before, voice = snapshot(case, mode, world)
            actor:runTrigger(actor, 0)
            local after, nowVoice = snapshot(case, mode, world)
            print(string.format("[MV-LAB-WIKI-OUTPUT-SAMPLES] %s %s %s gear cleanup before=%d,%d after=%d,%d\n",
                role, token, mode, before, voice, after, nowVoice))
            applied[mode] = true
        end
    end
    local a, b, first, second = snapshot(case, mode, world)
    sequence = sequence + 1
    print(string.format("[MV-LAB-WIKI-OUTPUT-SAMPLES] %s %s %s %s seq=%d arm=%d a=%d b=%d first=%s second=%s\n",
        role, token, mode, case, sequence, applied[case] and 1 or 0, a, b, first, second))
end

LoopAsync(500, function()
    if finished then return true end
    if not queued then
        queued = true
        ExecuteInGameThread(function()
            local ok, err = pcall(step)
            if not ok and tostring(err) ~= lastError then
                lastError = tostring(err)
                print("[MV-LAB-WIKI-OUTPUT-SAMPLES] " .. role .. " error " .. lastError .. "\n")
            end
            queued = false
        end)
    end
    return false
end)
