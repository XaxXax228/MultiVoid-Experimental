-- Runs in disposable Lab host and guest worlds on the game thread.
local helpers = require("UEHelpers")
local role = os.getenv("VOTVCOOP_LAB_STORY_ENTRY_ROLE")
local command = os.getenv("VOTVCOOP_LAB_STORY_ENTRY_COMMAND")
local simultaneous = os.getenv("VOTVCOOP_LAB_STORY_SIMULTANEOUS") == "1"
local last = ""
local queued = false
local start, movementMode, remote, remoteCollision
local rows = { arirShip = "event_arirShip", obelisk = "event_obelisk" }

local function sceneReading(event, world)
    if event == "arirShip" then
        for _, actor in ipairs(FindAllOf("arirShipAppear_C") or {}) do
            if actor:IsValid() and actor:GetWorld():GetAddress() == world:GetAddress()
                    and actor:GetFName():ToString() == "arirShipAppear_2" then
                local phase = actor.a_a_2C6617ED4975EC563C73D5B0DBE0638B
                local material = actor.StaticMesh:GetMaterial(0)
                local ok, value = pcall(function() return material:K2_GetScalarParameterValue(FName("alpha")) end)
                return string.format("visible=%s light=%.3f phase=%.4f material=%.4f",
                    tostring(actor.visible), actor.PointLight.Intensity, phase, ok and value or -1)
            end
        end
        return "controller=unresolved"
    end
    local counts = {}
    for _, class in ipairs({"obelisk_C", "prop_obelisk_C"}) do
        local count = 0
        for _, actor in ipairs(FindAllOf(class) or {}) do
            if helpers.GetKismetSystemLibrary():IsValid(actor) and actor:GetWorld():GetAddress() == world:GetAddress() then
                count = count + 1
            end
        end
        counts[#counts + 1] = class .. "=" .. count
    end
    return table.concat(counts, " ")
end

local function sample()
    local file = io.open(command, "r")
    if not file then return end
    local text = file:read("*a")
    file:close()
    local stage, event, when = text:match("^(%w+)/(%w+)/?(%d*)$")
    if not rows[event] then return end
    local gm = helpers.GetGameModeBase()
    if not gm:IsValid() or gm:GetClass():GetFName():ToString() ~= "mainGamemode_C" then return end
    local pawn = gm.mainPlayer
    if stage == "restore" then
        if start then
            pawn:K2_SetActorLocation(start, false, {}, true)
            pawn.CharacterMovement:SetMovementMode(movementMode, 0)
            if remote and remote:IsValid() then remote:SetActorEnableCollision(remoteCollision) end
            start = nil
        end
        print("[MV-LAB-STORY-ENTRY] " .. role .. " restored\n")
        return
    end
    local volume = gm.eventer[rows[event]].triggerBox
    if not pawn:IsValid() or not volume:IsValid() then return end
    local box = volume.Box
    local center = box:K2_GetComponentLocation()
    if text ~= last then
        if stage == "outside" then
            if not start then
                local p = pawn:K2_GetActorLocation()
                start = {X=p.X, Y=p.Y, Z=p.Z}
                movementMode = pawn.CharacterMovement.MovementMode
            end
            local forward = box:GetForwardVector()
            local dist = box:GetScaledBoxExtent().X + 2000
            pawn.CharacterMovement:DisableMovement()
            pawn:K2_SetActorLocation({X=center.X + forward.X * dist, Y=center.Y + forward.Y * dist,
                Z=center.Z + forward.Z * dist}, false, {}, true)
            if role == "Host" and not simultaneous then
                local puppet
                for _, other in ipairs(FindAllOf("mainPlayer_C") or {}) do
                    if other:IsValid() and other:GetWorld():GetAddress() == gm:GetWorld():GetAddress() and
                        other:GetAddress() ~= pawn:GetAddress() and not other:GetController():IsValid() then
                        assert(not puppet, "multiple candidate puppets")
                        puppet = other
                    end
                end
                if not puppet then return end
                if not remote then
                    remote = puppet
                    remoteCollision = puppet:GetActorEnableCollision()
                end
                puppet:SetActorEnableCollision(false)
            end
        elseif stage == "arm" and role == "Host" then
            gm.eventer:runEvent(FName(event), FName("None"))
        elseif stage == "enter" and (role == "Client" or simultaneous) then
            if when ~= "" and os.time() < tonumber(when) then return end
            pawn:K2_SetActorLocation(center, false, {}, true)
        elseif stage == "leave" and event == "arirShip" and role == "Host" then
            for _, actor in ipairs(FindAllOf("arirShipAppear_C") or {}) do
                if actor:IsValid() and actor:GetWorld():GetAddress() == gm:GetWorld():GetAddress()
                    and actor:GetFName():ToString() == "arirShipAppear_2" then actor:appear(false) end
            end
        end
        last = text
    end
    local pos = pawn:K2_GetActorLocation()
    local distance = math.sqrt((pos.X-center.X)^2 + (pos.Y-center.Y)^2 + (pos.Z-center.Z)^2)
    print(string.format("[MV-LAB-STORY-ENTRY] %s %s %s shots=%d armed=%d distance=%.0f\n",
        role, stage, event, volume.N, volume.IsActive and 1 or 0, distance))
    local ok, reading = pcall(sceneReading, event, gm:GetWorld())
    print(string.format("[MV-LAB-STORY-ENTRY] %s %s %s scene %s\n", role, stage, event, ok and reading or "unresolved"))
end

LoopAsync(simultaneous and 150 or 350, function()
    if not queued then
        queued = true
        ExecuteInGameThread(function()
            local ok, err = pcall(sample)
            if not ok then print("[MV-LAB-STORY-ENTRY] error " .. tostring(err) .. "\n") end
            queued = false
        end)
    end
    return false
end)
