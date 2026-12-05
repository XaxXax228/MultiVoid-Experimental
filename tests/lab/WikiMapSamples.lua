-- Test-only observation of the placed 0.9.0n actors and their native contact paths.
local helpers = require("UEHelpers")
local role = os.getenv("VOTVCOOP_LAB_WIKI_MAP_SAMPLES_ROLE")
local command = os.getenv("VOTVCOOP_LAB_WIKI_MAP_SAMPLES_COMMAND")
if (role ~= "Host" and role ~= "Client") or not command then return end

local placed = {
    { event = "white-door", class = "TheDoor_C", name = "TheDoor_2" },
    { event = "telephone-booth", class = "teleBooth_C", name = "teleBooth_2" },
    { event = "mannequins", class = "mannequinTp_C", name = "mannequinTp_2", key = "mannequinTp" },
    { event = "duck", class = "prop_duc_C", name = "prop_duc_5", key = "BCx67HZlXdY43_c04OJApg" },
    { event = "church", class = "church_C", name = "church_2" },
}
local doorOnly = os.getenv("VOTVCOOP_LAB_DOOR_ONLY") == "1"
if doorOnly then placed = {placed[1]} end
local logMarker = "[MV-LAB-WIKI-MAP-SAMPLES] "
local lastErrors = {}
local stage, sequence = "", 0
local queued, finished = false, false
local camera, previousView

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

local function key(actor)
    local field = actor.Key
    return field and field:ToString() or ""
end

local function locate(row, world)
    if valid(row.actor) and helpers.GetKismetSystemLibrary():IsValid(row.actor) then return row.actor end
    for _, actor in ipairs(actorsInWorld(row.class, world)) do
        if actor:GetFName():ToString() == row.name or (row.key and key(actor) == row.key) then
            row.actor = actor
            return actor
        end
    end
end

local function position(actor)
    if not valid(actor) then return end
    local at = actor:K2_GetActorLocation()
    return { X = at.X, Y = at.Y, Z = at.Z }
end

local function moved(a, b)
    if not a or not b then return false end
    return (a.X - b.X)^2 + (a.Y - b.Y)^2 + (a.Z - b.Z)^2 > 500^2
end

local function mannequinRoster(world)
    local seen, entries = {}, {}
    for _, class in ipairs({ "prop_mannequin_C", "prop_mannequin1_C" }) do
        for _, actor in ipairs(actorsInWorld(class, world)) do
            local id = key(actor)
            if id:match("^[%w_%-]+$") and id ~= "None" and not seen[id] then
                local at = position(actor)
                seen[id] = true
                entries[#entries + 1] = string.format("%s:%.1f,%.1f,%.1f", id, at.X, at.Y, at.Z)
            end
        end
    end
    table.sort(entries)
    return table.concat(entries, ";")
end

local function setObserver(world)
    local pc = helpers.GetPlayerController()
    if not valid(pc) then return false end
    if not valid(camera) then
        previousView = pc:GetViewTarget()
        if not valid(previousView) then return false end
        camera = world:SpawnActor(StaticFindObject("/Script/Engine.CameraActor"),
            { X = 0, Y = 0, Z = 180000 }, { Pitch = 85, Yaw = 0, Roll = 0 })
        if not valid(camera) then return false end
        pc:SetViewTargetWithBlend(camera, 0, 0, 0, false)
        return false
    end
    local manager = pc.PlayerCameraManager
    return valid(manager) and manager:GetCameraLocation().Z > 150000
end

local function restoreObserver()
    if not valid(camera) then return end
    local pc = helpers.GetPlayerController()
    if valid(pc) and valid(previousView) then pc:SetViewTargetWithBlend(previousView, 0, 0, 0, false) end
    camera:K2_DestroyActor()
    camera = nil
end

local function tryMannequinRoll(row, actor, gm)
    -- timeZ is the cycle's transient projection. Its own tick regenerates it from 'day'.
    local cycle = gm.daynightCycle
    local clock = cycle.timeZ
    local hour = clock.X
    local ok, err = pcall(function()
        if hour > 6 and hour < 18 then clock.X = 2 end
        local eventHour = cycle.timeZ.X
        assert(eventHour <= 6 or eventHour >= 18, "native night gate did not see the test hour")
        for _ = 1, 4 do
            if row.tries >= 96 or not helpers.GetKismetSystemLibrary():IsValid(actor) then break end
            row.tries = row.tries + 1
            actor:ReceiveTick(0.0)
        end
    end)
    if clock.X ~= hour then clock.X = hour end
    if not ok then error(err) end
end

local function tryDuckRecovery(row, actor)
    -- In the cooked graph both below-world recovery and the unwatched timer enter the
    -- same random trace-and-relocate branch at bytecode offset 279. Leave its result alone.
    local original = position(actor)
    actor:K2_SetActorLocation({ X = original.X, Y = original.Y, Z = -1000100 }, false, {}, true)
    local staged = position(actor)
    if not staged or staged.Z >= -1000000 then return end
    local ok, err = pcall(function() actor:ReceiveTick(0.0) end)
    local result = position(actor)
    if result and result.Z < -1000000 then
        actor:K2_SetActorLocation(original, false, {}, true)
    end
    row.recovered = ok and result and result.Z >= -1000000
    if not ok then error(err) end
end

local function activate(row, actor, gm, offscreen)
    if not valid(actor) or not row.before then return end
    local event = row.event
    if event == "white-door" and row.tries == 0 then
        row.tries = 1
        if os.getenv("VOTVCOOP_LAB_MIRROR_CLEANUP") == "1" then
            -- The stock actor is parked at (500000,500000,0). Its open graph
            -- requires a clear 1000-unit sphere. Stage only the host transform.
            local p = position(gm.mainPlayer)
            actor:K2_SetActorLocation({X=p.X+2400,Y=p.Y,Z=p.Z+3000}, false, {}, true)
        end
        actor:open()
    elseif event == "telephone-booth" and row.tries < 64 and not moved(row.before, position(actor)) then
        row.tries = row.tries + 1
        actor:timer()
    elseif event == "mannequins" and offscreen and row.tries < 96 then
        tryMannequinRoll(row, actor, gm)
    elseif event == "duck" and row.tries == 0 and not moved(row.before, position(actor)) then
        row.tries = 1
        tryDuckRecovery(row, actor)
    elseif event == "church" and offscreen and row.tries < 20 and sequence % 3 == 0 and not moved(row.before, position(actor)) then
        row.tries = row.tries + 1
        actor:ReceiveTick(0.0)
    end
end

local function playing(component)
    if not valid(component) then return -1 end
    local ok, active = pcall(function() return component:IsPlaying() end)
    if not ok then return -1 end
    return active and 1 or 0
end

local function observe(row, actor, world, token)
    local at = position(actor)
    if stage == "before" and at and not row.before then row.before = at end
    local alpha, light, audio = -1, -1, -1
    local poses = "-"
    if row.event == "white-door" and at then
        alpha = actor.alpha
        light = actor.RectLight:IsVisible() and 1 or 0
        audio = playing(actor.openSound)
    elseif row.event == "duck" and at then
        audio = playing(actor.qwak)
    elseif row.event == "mannequins" then
        poses = mannequinRoster(world)
    end
    row.peakAlpha = math.max(row.peakAlpha, alpha)
    row.peakLight = math.max(row.peakLight, light)
    row.peakAudio = math.max(row.peakAudio, audio)
    print(string.format("%s%s %s %s %s seq=%d found=%d x=%.1f y=%.1f z=%.1f alpha=%.3f light=%d audio=%d tries=%d recovered=%d peakAlpha=%.3f peakLight=%d peakAudio=%d poses=%s\n",
        logMarker, role, token, stage, row.event, sequence, at and 1 or 0,
        at and at.X or 0, at and at.Y or 0, at and at.Z or 0, alpha, light, audio, row.tries,
        row.recovered and 1 or 0, row.peakAlpha, row.peakLight, row.peakAudio, poses))
end

local function checked(label, operation)
    local ok, failure = pcall(operation)
    if not ok and lastErrors[label] ~= tostring(failure) then
        lastErrors[label] = tostring(failure)
        print(logMarker .. role .. " error " .. label .. " " .. tostring(failure) .. "\n")
    end
    return ok and failure
end

local function sample()
    local file = io.open(command, "r")
    if not file then return end
    local token, nextStage = file:read("*a"):match("^(%x+)%s+(%w+)$")
    file:close()
    if not token then return end
    if nextStage == "done" then
        checked("observer", restoreObserver)
        finished = true
        return
    end
    local gm = helpers.GetGameModeBase()
    if not valid(gm) or gm:GetClass():GetFName():ToString() ~= "mainGamemode_C" then return end
    local world = gm:GetWorld()
    if not valid(world) then return end
    if nextStage ~= stage then
        stage, sequence = nextStage, 0
        if stage == "snapshot" then checked("observer", restoreObserver) end
        if stage == "before" or stage == "activate" then
            for _, row in ipairs(placed) do
                row.peakAlpha, row.peakLight, row.peakAudio = -1, -1, -1
                row.tries = 0
            end
        end
    end
    sequence = sequence + 1
    local offscreen = false
    if stage == "activate" and role == "Host" and not doorOnly then
        offscreen = checked("observer", function() return setObserver(world) end)
    end
    for _, row in ipairs(placed) do
        if stage == "activate" and role == "Host" then
            checked(row.event .. "-activate", function() activate(row, locate(row, world), gm, offscreen) end)
        end
        if row.event == "white-door" and (stage == "outer" or stage == "inner" or stage == "park" or stage == "walkin" or stage == "back") then
            checked("door-contact", function()
                local actor = locate(row, world)
                if not valid(actor) then return end
                local pawn = gm.mainPlayer
                local part = stage == "inner" and actor.Sphere1 or actor.Sphere
                local callback = stage == "inner" and
                    "BndEvt__TheDoor_Sphere1_K2Node_ComponentBoundEvent_1_ComponentBeginOverlapSignature__DelegateSignature" or
                    "BndEvt__TheDoor_Sphere_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature"
                if row.lastContact ~= stage and (stage == "outer" or stage == "inner") and role == "Client" then
                    local before = actor.moveDir
                    actor[callback](actor, part, gm.mainPlayer, gm.mainPlayer.CapsuleComponent, 0, false, {})
                    print(string.format("%s%s %s %s contact before=%d after=%d\n",logMarker, role, token, stage,
                        before and 1 or 0, actor.moveDir and 1 or 0))
                    row.lastContact = stage
                elseif stage == "park" and not row.parked then
                    if role == "Host" then
                        for _, other in ipairs(actorsInWorld("mainPlayer_C", world)) do
                            if other:GetAddress() ~= pawn:GetAddress() and not valid(other:GetController()) then
                                row.puppet = other
                                row.collision = other:GetActorEnableCollision()
                                other:SetActorEnableCollision(false)
                                break
                            end
                        end
                        if not valid(row.puppet) then return end
                    end
                    row.origin = position(pawn)
                    row.movement = pawn.CharacterMovement.MovementMode
                    pawn.CharacterMovement:DisableMovement()
                    local c = part:K2_GetComponentLocation()
                    pawn:K2_SetActorLocation({X=c.X + part:GetScaledSphereRadius() + 1500,Y=c.Y,Z=c.Z}, false, {}, true)
                    row.parked = true
                elseif stage == "walkin" and role == "Client" and row.lastContact ~= stage then
                    local c = part:K2_GetComponentLocation()
                    pawn:K2_SetActorLocation(c, false, {}, true)
                    local p = position(pawn)
                    local d = math.sqrt((p.X-c.X)^2 + (p.Y-c.Y)^2 + (p.Z-c.Z)^2)
                    print(string.format("%s%s %s %s contactDistance=%.0f\n",logMarker, role,token,stage,d))
                    row.lastContact = stage
                elseif stage == "back" and row.parked then
                    pawn:K2_SetActorLocation(row.origin, false, {}, true)
                    pawn.CharacterMovement:SetMovementMode(row.movement,0)
                    if valid(row.puppet) then row.puppet:SetActorEnableCollision(row.collision) end
                    row.parked = false
                end
                print(string.format("%s%s %s %s direction=%d alpha=%.3f parked=%d\n",logMarker,role,token,stage,
                    actor.moveDir and 1 or 0, actor.alpha, row.parked and 1 or 0))
            end)
        end
        checked(row.event .. "-observe", function() observe(row, locate(row, world), world, token) end)
    end
end

LoopAsync(400, function()
    if finished then return true end
    if not queued then
        queued = true
        ExecuteInGameThread(function()
            checked("sample", sample)
            queued = false
        end)
    end
    return false
end)
