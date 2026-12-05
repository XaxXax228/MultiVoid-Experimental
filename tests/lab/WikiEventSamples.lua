-- Runs only inside the two disposable Lab peers. The host calls the actual game entry points.
local helpers = require("UEHelpers")
local role = os.getenv("VOTVCOOP_LAB_WIKI_EVENT_SAMPLES_ROLE")
local command = os.getenv("VOTVCOOP_LAB_WIKI_EVENT_SAMPLES_COMMAND")
if (role ~= "Host" and role ~= "Client") or not command then return end

local queued, finished = false, false
local stage, previousError = "", ""
local sequence, fogRolls, peakEggs = 0, 0, 0
local eggRequested, fogStarted, fogEnding = false, false, false

local function valid(object)
    return object and object:IsValid()
end

local function actorsInWorld(class, world)
    local actors = {}
    local system = helpers.GetKismetSystemLibrary()
    local worldAddress = world:GetAddress()
    for _, actor in ipairs(FindAllOf(class) or {}) do
        if valid(actor) and system:IsValid(actor) then
            local actorWorld = actor:GetWorld()
            if valid(actorWorld) and actorWorld:GetAddress() == worldAddress then
                actors[#actors + 1] = actor
            end
        end
    end
    return actors
end

local function numberField(object, property)
    if not valid(object) then return -1 end
    local ok, value = pcall(function() return object[property] end)
    if ok and type(value) == "number" then return value end
    return -1
end

local function observe()
    local file = io.open(command, "r")
    if not file then return end
    local token, nextStage = file:read("*a"):match("^(%x+)%s+([%w%-]+)$")
    file:close()
    if not token then return end
    if nextStage == "done" then finished = true; return end

    local gm = helpers.GetGameModeBase()
    if not valid(gm) or gm:GetClass():GetFName():ToString() ~= "mainGamemode_C" then return end
    local world = gm:GetWorld()
    if not valid(world) then return end
    local cycle = gm.daynightCycle
    if nextStage ~= stage then
        stage = nextStage
        sequence = 0
    end

    if stage == "eggvasion" and role == "Host" and not eggRequested and valid(gm.eventer) then
        eggRequested = true
        gm.eventer:runEvent(FName("eggvasion"), FName("None"))
    end

    local controllers, eggs, expected = 0, 0, -1
    if stage == "before-eggs" or stage == "eggvasion" then
        local eggers = actorsInWorld("superEgger_C", world)
        controllers = #eggers
        eggs = #actorsInWorld("eg_C", world)
        peakEggs = math.max(peakEggs, eggs)
        local size = numberField(eggers[1], "size")
        if size >= 0 then expected = (size + 1) ^ 2 end
    end

    local fogCount, rolling = 0, 0
    local alpha, thick, density, finalDensity = -1, -1, -1, -1
    if stage == "before-fog" or stage == "superfog" or stage == "superfog-clear" then
        if not valid(cycle) then return end
        local fog = actorsInWorld("superFog_C", world)
        if valid(cycle.fogEventObject) or cycle.permanentFog then rolling = 1 end
        if stage == "superfog" and role == "Host" and rolling == 0 then
            -- The callback retains the game's 5% draw. Stop at the first natural birth.
            if not fogStarted then
                for _ = 1, 4 do
                    if #fog > 0 or fogRolls >= 120 then break end
                    fogRolls = fogRolls + 1
                    cycle:superFogEvent()
                    fog = actorsInWorld("superFog_C", world)
                end
                if #fog == 1 and fogRolls > 0 then
                    fogStarted = true
                    -- Observe an established phase without shortening the controller's own graph.
                    fog[1].alpha = math.max(0.20, fog[1].alpha)
                end
            end
        elseif stage == "superfog-clear" and role == "Host" and fogStarted and not fogEnding and #fog == 1 then
            fogEnding = true
            -- Its own next ticks reset thickFog and destroy the controller and its visitor.
            fog[1].alpha = math.max(0.995, fog[1].alpha)
        end
        fogCount = #fog
        alpha = numberField(fog[1], "alpha")
        thick = numberField(cycle, "thickFog")
        finalDensity = numberField(cycle, "finalFogDensity")
        density = numberField(cycle.ExponentialHeightFog, "FogDensity")
    end

    sequence = sequence + 1
    print(string.format("[MV-LAB-WIKI-EVENT-SAMPLES] %s %s %s seq=%d eggCalled=%d controllers=%d eggs=%d peakEggs=%d expected=%d fog=%d rolls=%d fogStarted=%d fogEnding=%d rolling=%d alpha=%.6f thick=%.6f density=%.6f finalDensity=%.6f\n",
        role, token, stage, sequence, eggRequested and 1 or 0, controllers, eggs, peakEggs, expected,
        fogCount, fogRolls, fogStarted and 1 or 0, fogEnding and 1 or 0, rolling, alpha, thick, density, finalDensity))
end

LoopAsync(400, function()
    if finished then return true end
    if not queued then
        queued = true
        ExecuteInGameThread(function()
            local ok, err = pcall(observe)
            if not ok and tostring(err) ~= previousError then
                previousError = tostring(err)
                print("[MV-LAB-WIKI-EVENT-SAMPLES] " .. role .. " error " .. previousError .. "\n")
            end
            queued = false
        end)
    end
    return false
end)
