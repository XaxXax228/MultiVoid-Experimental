-- Observe the shipped shack trigger and its placed sound in disposable Lab worlds.
local helpers = require("UEHelpers")
local role = os.getenv("VOTVCOOP_LAB_HOOFPRINTS_ROLE")
local command = os.getenv("VOTVCOOP_LAB_HOOFPRINTS_COMMAND")
if not role or not command then return end

local volumeName, volumeKey = "trigger_box_N_2", "Qq7kBcfAC7lwu3eckjDH3g"
local soundName, soundKey = "trigger_sound3_2", "Fx4kclR7D-t9gbcAVP2J_w"
local mode, originalPosition, last, lastPlaying = nil, nil, "", false
local plays, queued = 0, false
local pausedPuppets = {}

local function placed(class, name, key, world)
    for _, actor in ipairs(FindAllOf(class) or {}) do
        if actor:IsValid() and actor:GetWorld():GetAddress() == world:GetAddress()
                and actor:GetFName():ToString() == name and actor.key:ToString() == key then
            return actor
        end
    end
end

local function distant(box, center)
    local direction = box:GetForwardVector()
    local distance = box:GetScaledBoxExtent().X + 2000
    return {
        X = center.X + distance * direction.X,
        Y = center.Y + distance * direction.Y,
        Z = center.Z + distance * direction.Z
    }
end

local function disableIncidentalTouches(pawn, world)
    local count = 0
    for _, actor in ipairs(FindAllOf("mainPlayer_C") or {}) do
        if actor:IsValid() and actor:GetWorld():GetAddress() == world:GetAddress()
                and actor:GetAddress() ~= pawn:GetAddress() and not actor:GetController():IsValid() then
            local address = actor:GetAddress()
            if not pausedPuppets[address] then
                pausedPuppets[address] = { actor = actor, collision = actor:GetActorEnableCollision() }
            end
            actor:SetActorEnableCollision(false)
            count = count + 1
        end
    end
    return count
end

local function sample()
    local file = io.open(command, "r")
    if not file then return end
    local text = file:read("*a")
    file:close()
    local stage = text:match("^(%a+)$")
    if not stage then return end
    local gm = helpers.GetGameModeBase()
    if not gm:IsValid() or gm:GetClass():GetFName():ToString() ~= "mainGamemode_C" then return end
    local pawn, world = gm.mainPlayer, gm:GetWorld()
    if not pawn:IsValid() then return end
    if stage == "restore" then
        if originalPosition then
            pawn:K2_SetActorLocation(originalPosition, false, {}, true)
            pawn.CharacterMovement:SetMovementMode(mode, 0)
            originalPosition = nil
        end
        for _, saved in pairs(pausedPuppets) do
            if saved.actor:IsValid() then saved.actor:SetActorEnableCollision(saved.collision) end
        end
        pausedPuppets = {}
        if stage ~= last then print("[MV-LAB-HOOFPRINTS] " .. role .. " restored\n") end
        last = stage
        return
    end
    local volume = placed("trigger_box_N_C", volumeName, volumeKey, world)
    local sound = placed("trigger_sound_C", soundName, soundKey, world)
    if not volume or not sound or not volume.Box:IsValid() or not sound.Audio:IsValid() then return end
    local box, audio = volume.Box, sound.Audio
    local center = box:K2_GetComponentLocation()
    local count = 0
    if role == "Host" and stage ~= "rejoin" then count = disableIncidentalTouches(pawn, world) end
    if stage ~= last and role ~= "Observer" then
        if stage == "outside" or stage == "leave" then
            if not originalPosition then
                local point = pawn:K2_GetActorLocation()
                originalPosition = { X=point.X, Y=point.Y, Z=point.Z }
                mode = pawn.CharacterMovement.MovementMode
            end
            pawn.CharacterMovement:DisableMovement()
            pawn:K2_SetActorLocation(distant(box, center), false, {}, true)
        elseif (stage == "enter" or stage == "repeat") and role == "Client" then
            pawn:K2_SetActorLocation(center, false, {}, true)
        end
    end
    last = stage
    local playing = audio:IsPlaying()
    if playing and not lastPlaying then plays = plays + 1 end
    lastPlaying = playing
    local pos, origin = pawn:K2_GetActorLocation(), audio:K2_GetComponentLocation()
    local distance = math.sqrt((pos.X-center.X)^2 + (pos.Y-center.Y)^2 + (pos.Z-center.Z)^2)
    local listener = math.sqrt((pos.X-origin.X)^2 + (pos.Y-origin.Y)^2 + (pos.Z-origin.Z)^2)
    local wave, attenuation = audio.Sound, audio.AttenuationSettings
    print(string.format("[MV-LAB-HOOFPRINTS] %s %s shots=%d active=%d collision=%s distance=%.0f puppets=%d plays=%d playing=%d wave=%s attenuation=%s gain=%.2f origin=%.0f,%.0f,%.0f listener=%.0f\n",
        role, stage, volume.N, volume.IsActive and 1 or 0, tostring(box:GetCollisionEnabled()),
        distance, count, plays, playing and 1 or 0, wave:IsValid() and wave:GetFName():ToString() or "missing",
        attenuation:IsValid() and attenuation:GetFName():ToString() or "missing", audio.VolumeMultiplier,
        origin.X, origin.Y, origin.Z, listener))
end

LoopAsync(160, function()
    if not queued then
        queued = true
        ExecuteInGameThread(function()
            local ok, err = pcall(sample)
            if not ok then print("[MV-LAB-HOOFPRINTS] " .. role .. " error " .. tostring(err) .. "\n") end
            queued = false
        end)
    end
    return false
end)
