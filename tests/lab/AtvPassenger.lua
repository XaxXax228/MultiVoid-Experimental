local helpers = require("UEHelpers")
local role = os.getenv("VOTVCOOP_LAB_ATV_PASSENGER_ROLE")
local command = os.getenv("VOTVCOOP_LAB_ATV_PASSENGER_COMMAND")
if not role or not command then return end

local function valid(obj) return obj and obj:IsValid() end
local function same(a, b) return valid(a) and valid(b) and a:GetAddress() == b:GetAddress() end
local function report(stage, fields)
    print("[MV-LAB-ATV-PASSENGER] " .. role .. " " .. stage .. " " .. fields .. "\n")
end

local function atv(world)
    for _, actor in pairs(FindAllOf("ATV_C") or {}) do
        if valid(actor) and same(actor:GetWorld(), world) and actor.Key:ToString():lower() == "atv" then
            return actor
        end
    end
end

local function distance(a, b)
    return math.sqrt((a.X-b.X)^2 + (a.Y-b.Y)^2 + (a.Z-b.Z)^2)
end

local function point(origin, direction, length, height)
    return { X=origin.X+direction.X*length, Y=origin.Y+direction.Y*length,
        Z=origin.Z+height }
end

local function gripDistance(quad, body, wristName, lateral)
    local bar = quad.cq_handle
    local wrist = FName(wristName)
    if not valid(bar) or not valid(body) or not body:DoesSocketExist(wrist) then return -1 end
    local origin = bar:K2_GetComponentLocation()
    local forward, right, up = bar:GetForwardVector(), bar:GetRightVector(), bar:GetUpVector()
    local target = {
        X = origin.X - 7.1*forward.X + lateral*right.X + 12.6*up.X,
        Y = origin.Y - 7.1*forward.Y + lateral*right.Y + 12.6*up.Y,
        Z = origin.Z - 7.1*forward.Z + lateral*right.Z + 12.6*up.Z,
    }
    return distance(body:GetSocketLocation(wrist), target)
end

local rideStart
local function action(stage)
    local gm = helpers.GetGameModeBase()
    if not valid(gm) or gm:GetClass():GetFName():ToString() ~= "mainGamemode_C" then return false end
    local world, pawn = gm:GetWorld(), gm.mainPlayer
    local quad = atv(world)
    if not valid(quad) or not valid(pawn) then return false end
    local driving = quad.isDriven and same(quad.Player, pawn)
    local origin = quad:K2_GetActorLocation()
    local right = quad:GetActorRightVector()
    if stage == "approach" or stage == "far" then
        local dest = point(origin, right, stage == "far" and 650 or 135, 95)
        pawn:K2_SetActorLocation(dest, false, {}, true)
    elseif stage == "driver" then
        quad:actionName(pawn, {}, "sit")
    elseif stage == "use" or stage == "leave" then
        local formerAim = pawn.lookAtActor
        if stage == "use" then pawn.lookAtActor = quad end
        pawn:InpActEvt_use_K2Node_InputActionEvent_41({KeyName=FName("E")})
        if stage == "use" then pawn.lookAtActor = formerAim end
    elseif stage == "look" then
        local controller = helpers.GetPlayerController()
        if not valid(controller) then return false end
        local view = controller:GetControlRotation()
        controller:SetControlRotation({Pitch=24, Yaw=view.Yaw+18, Roll=0})
    elseif stage == "park" then
        quad.input_forward = false
        quad.input_back = false
        quad.brake = true
        quad:setBrake()
    elseif stage == "drive" or stage == "reverse" then
        if not driving then error("the driver lost possession") end
        quad.brake = false
        quad:setBrake()
        quad.input_forward = stage == "drive"
        quad.input_back = stage == "reverse"
    elseif stage == "driver_exit" then
        quad.input_forward = false
        quad.input_back = false
        quad:dismount()
    end
    local movement = pawn.CharacterMovement
    local walkingTick = valid(movement) and movement:IsComponentTickEnabled()
    local collides = pawn:GetActorEnableCollision()
    local loc = pawn:K2_GetActorLocation()
    local seated = not driving and not collides and not walkingTick
    if stage == "mark" then rideStart = loc end
    local moved = rideStart and distance(loc, rideStart) or -1
    local gap = distance(loc, origin)
    local heading = quad:GetActorForwardVector()
    local offset = (loc.X-origin.X)*heading.X + (loc.Y-origin.Y)*heading.Y + (loc.Z-origin.Z)*heading.Z
    local rear = point(origin, heading, -84, 90)
    local mirrorGap, mirror = 99999, nil
    for _, other in pairs(FindAllOf("mainPlayer_C") or {}) do
        if valid(other) and not same(other, pawn) and same(other:GetWorld(), world) then
            local gapToRear = distance(other:K2_GetActorLocation(), rear)
            if gapToRear < mirrorGap then mirrorGap, mirror = gapToRear, other end
        end
    end
    local montage, pelvisForward, pelvisHeight = 0, -999, -999
    if valid(mirror) and valid(mirror.mesh_playerVisible) then
        local mesh = mirror.mesh_playerVisible
        local anim = mesh:GetAnimInstance()
        if valid(anim) and valid(anim:GetCurrentActiveMontage()) then montage = 1 end
        local pelvis = FName("pelvis")
        if montage == 1 and mesh:DoesSocketExist(pelvis) then
            local hip = mesh:GetSocketLocation(pelvis)
            local up = quad:GetActorUpVector()
            local dx, dy, dz = hip.X-origin.X, hip.Y-origin.Y, hip.Z-origin.Z
            pelvisForward = dx*heading.X + dy*heading.Y + dz*heading.Z
            pelvisHeight = dx*up.X + dy*up.Y + dz*up.Z
        end
    end
    local controller = helpers.GetPlayerController()
    local camera = valid(controller) and controller.PlayerCameraManager
    local pitch = valid(camera) and camera:GetCameraRotation().Pitch or -999
    local leftGrip, rightGrip = -1, -1
    if valid(mirror) and montage == 1 then
        leftGrip = gripDistance(quad, mirror.Mesh, "hand_L", -35.3)
        rightGrip = gripDistance(quad, mirror.Mesh, "hand_R", 35.3)
    end
    report(stage, string.format("driving=%d seated=%d gap=%.1f moved=%.1f forward=%.1f collision=%d puppet=%.1f pitch=%.1f montage=%d movement=%d pelvis_forward=%.1f pelvis_height=%.1f left_grip=%.1f right_grip=%.1f",
        driving and 1 or 0, seated and 1 or 0, gap, moved, offset,
        collides and 1 or 0, mirrorGap, pitch, montage, walkingTick and 1 or 0,
        pelvisForward, pelvisHeight, leftGrip, rightGrip))
    return true
end

local previous, queued
LoopAsync(160, function()
    if queued then return false end
    queued = true
    ExecuteInGameThread(function()
        queued = false
        local file = io.open(command, "r")
        if not file then return end
        local line = file:read("*l") or ""
        file:close()
        if line == previous then return end
        local side, stage, serial = line:match("^(%a+)/(%a[%a_]*)/(%d+)$")
        if not side or not stage or not serial or (side ~= role and side ~= "Both") then return end
        local ok, done = pcall(action, stage)
        if not ok then
            report("error", stage .. " " .. tostring(done))
            previous = line
        elseif done then
            previous = line
        end
    end)
    return false
end)
