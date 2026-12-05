-- Disposable 0.9.0n pair. Exercise the refiner's stock level-three branch and
-- measure the timer on the resulting host controller and guest mirror.
local helpers = require("UEHelpers")
local role = os.getenv("VOTVCOOP_LAB_EVIL_SIGNAL_ROLE")
local path = os.getenv("VOTVCOOP_LAB_EVIL_SIGNAL_COMMAND")
if not path or (role ~= "Host" and role ~= "Client") then return end
local marker = "[MV-LAB-EVIL-SIGNAL] " .. role .. " "
local signalKey = "signal_35_B233DB2C4C2201A4A75992ADBFC69B1B"
local levelKey = "level_8_986E7CB3437BFD9FC9F6DF824C794EA8"
local sizeKey = "size_4_C0BC00CB4E2BC1C588F54A9817B305BC"
local decodedKey = "decoded_5_A9CAC26F480C342A406FFFB77DD0AB68"
local processKey = "upg_processLvl_14_FA6136B44E749353CEF771AB0493F1A8"
local textKey = "text_11_B74A8FDC40C1F46E42A9F382C0EFA6FF"
-- Game.locres, key 040C4C8E4BC8C9C5A4181E9C2951628B.
local cancellation = {
    ["#############G###O#################################O########################D#####"] = true,
    ["#############Х###O#################################Р###########О############Ш#####"] = true,
}
local previous, actor, initialMail, working = "", nil, nil, false
local inputPrepared, pressed, fastForwarded = false, false, false
local fixtureDrive, spawnedAt
local aimSamples = 0
local function live(v)
    return v and v:IsValid() and helpers.GetKismetSystemLibrary():IsValid(v)
end
local function actors(class, world)
    local entries, result = {}, {}
    local path = class == "theEvil_C" and "/Game/objects/theEvil.theEvil_C"
        or "/Game/test/analogDScreenTest.analogDScreenTest_C"
    local cls = StaticFindObject(path)
    if not live(cls) then return result end
    helpers.GetGameplayStatics():GetAllActorsOfClass(world, cls, entries)
    for _, entry in ipairs(entries) do
        local v = entry:get()
        if live(v) then result[#result+1] = v end
    end
    return result
end
local function clearedMail(save)
    local count = 0
    for i = 1, #save.emails do
        local body = save.emails[i][textKey]:ToString()
        if cancellation[body] then count = count + 1 end
    end
    return count
end
-- The player's own trace supplies both weak object pointers to useSelectedAction.
local function aimAtStart(pawn, button)
    local seen = pawn.lookAtComponent
    if pawn.hitResult.bBlockingHit and live(seen) and seen:GetAddress() == button:GetAddress() then return true end
    local offsets = {{0,0,45},{0,45,24},{45,0,24},{0,-45,24},{-45,0,24},{0,0,14}}
    local trial = math.floor(aimSamples / 4) % #offsets + 1
    local offset = offsets[trial]
    local target = button:K2_GetComponentLocation()
    local eye = {X=target.X+offset[1], Y=target.Y+offset[2], Z=target.Z+offset[3]}
    local now = pawn.Camera:K2_GetComponentLocation()
    local body = pawn:K2_GetActorLocation()
    pawn.CharacterMovement:StopMovementImmediately()
    pawn.CharacterMovement:DisableMovement()
    pawn:K2_SetActorLocation({X=body.X+eye.X-now.X,Y=body.Y+eye.Y-now.Y,Z=body.Z+eye.Z-now.Z},false,{},true)
    helpers.GetPlayerController():SetControlRotation(helpers.GetKismetMathLibrary():FindLookAtRotation(eye,target))
    if aimSamples % 4 == 0 then
        print(string.format("%saim trial=%d seen=%s\n",marker,trial,live(seen) and seen:GetFName():ToString() or "none"))
    end
    aimSamples = aimSamples + 1
    return false
end
local function sample()
    local f = io.open(path, "r")
    if not f then return end
    local stage = f:read("*l")
    f:close()
    if not stage or stage == "" then return end
    local gm = helpers.GetGameModeBase()
    if not live(gm) or gm:GetClass():GetFName():ToString() ~= "mainGamemode_C" or not live(gm.saveSlot) then return end
    local world, save = gm:GetWorld(), gm.saveSlot
    if stage == "guestSetup" then
        local desk = actors("analogDScreenTest_C", world)[1]
        if not live(desk) then return end
        local slot = desk.obj_driveSlot_comp
        if not live(slot) then return end
        if not initialMail then initialMail = clearedMail(save) end
        if not inputPrepared then
            if role == "Host" then
                assert(#actors("theEvil_C", world) == 0 and not desk.comp_isDecodeActive, "occupied refiner or active event")
                if not live(slot.drive) then
                    local now = helpers.GetGameplayStatics():GetTimeSeconds(gm)
                    if not fixtureDrive then
                        local loc = slot:K2_GetActorLocation()
                        fixtureDrive = world:SpawnActor(StaticFindObject("/Game/objects/prop_drive.prop_drive_C"),
                            {X=loc.X + 120,Y=loc.Y,Z=loc.Z}, {})
                        assert(live(fixtureDrive), "fixture drive failed to spawn")
                        spawnedAt = now
                        return
                    end
                    -- Let the birth reach the prop registry before the slot announces its drive.
                    if now - spawnedAt < 1.5 then return end
                    slot:putDriveIn(fixtureDrive)
                    assert(live(slot.drive), "host slot rejected its fixture drive")
                end
                save.upgrades[processKey] = 3
                desk.active_comp = true
                local row = desk.comp_data_0
                row[signalKey], row[levelKey] = FName("evil"), 2
                row[sizeKey], row[decodedKey] = 1000000, 1000000
                desk:updComp(true)
            end
            inputPrepared = true
        end
        if role == "Client" and not aimAtStart(gm.mainPlayer,desk.button_comp_start) then return end
        if previous ~= stage and live(slot.drive) and desk.comp_data_0[signalKey]:ToString() == "evil"
            and desk.comp_data_0[levelKey] == 2 then
            previous = stage
            print(marker .. "guestSetup ready=1\n")
        end
    elseif stage == "guestPress" then
        local desk = actors("analogDScreenTest_C", world)[1]
        if not live(desk) then return end
        if role == "Client" and not pressed then
            local pawn = gm.mainPlayer
            if not aimAtStart(pawn,desk.button_comp_start) then return end
            pressed = true
            pawn:buildActionList()
            pawn:useSelectedAction()
            print(marker .. "guestPress submitted=1 trace=" .. pawn.lookAtComponent:GetFName():ToString() .. "\n")
        elseif role == "Host" and desk.comp_isDecodeActive and not fastForwarded then
            fastForwarded = true
            desk.comp_progress = 100
            print(marker .. "guestPress latched=1\n")
        end
        if previous ~= stage and desk.comp_data_0[levelKey] == 3 then
            local list = actors("theEvil_C", world)
            if #list == 0 then return end
            assert(#list == 1, "duplicate signal controllers")
            actor = list[1]
            local activeAtBirth = actor.active
            if role == "Host" then assert(activeAtBirth, "native refiner spawned an inactive host controller") end
            -- A live guest spawn may be a dormant mirror. Exercise the guard on the
            -- actual keyed mirror in the same active state restored by a cold join.
            actor.active = true
            actor.time = 90
            actor:ReceiveTick(30)
            actor.active = activeAtBirth
            previous = stage
            print(string.format("%sarm count=1 timer=%.1f worldActor=1 activeAtBirth=%s\n", marker, actor.time,tostring(activeAtBirth)))
        end
    elseif stage == "arm" and previous ~= stage then
        if not initialMail then initialMail = clearedMail(save) end
        if role == "Host" then
            previous = stage
            assert(#actors("theEvil_C", world) == 0, "pre-existing controller; invalid slot")
            local desk = assert(actors("analogDScreenTest_C", world)[1])
            local row = desk.comp_data_0
            local oldSignal, oldLevel = row[signalKey]:ToString(), row[levelKey]
            row[signalKey], row[levelKey] = FName("evil"), 3
            -- The refiner's native branch includes the validity check on gm.evil.
            -- Repeat it to prove that a second completion cannot double-arm it.
            desk:ExecuteUbergraph_analogDScreenTest(70446)
            desk:ExecuteUbergraph_analogDScreenTest(70446)
            row[signalKey], row[levelKey] = FName(oldSignal), oldLevel
            actor = gm.evil
        else
            local mirrors = actors("theEvil_C", world)
            if #mirrors == 0 then return end
            previous = stage
            actor = mirrors[1]
            actor.active = true
        end
        assert(live(actor) and actor.active and #actors("theEvil_C", world) == 1, "invalid armed controller")
        -- Use positive time for both so even a failed guest guard cannot end the run.
        actor.time = 90
        actor:ReceiveTick(30)
        print(string.format("%sarm count=1 timer=%.1f worldActor=1\n", marker, actor.time))
    elseif stage == "hold" and previous ~= stage and role == "Host" then
        previous = stage
        assert(live(actor) and actor.active, "host lost controller before cold join")
        -- Allow the new process to start and finish loading the host world.
        actor.time = 900
        print(marker .. "hold active=1\n")
    elseif stage == "rejoined" and previous ~= stage then
        previous = stage
        local list = actors("theEvil_C", world)
        if role == "Host" then
            assert(#list == 1 and live(actor) and actor.active and actor.time > 0, "host timer expired before join")
        else
            initialMail = clearedMail(save)
            assert(#list <= 1, "duplicate restored signal controllers")
            if #list == 1 then
                actor = list[1]
                local before = actor.time
                actor:ReceiveTick(1)
                assert(actor.time == before, "restored guest countdown advanced")
            end
        end
        print(string.format("%srejoined count=%d active=%d\n", marker, #list,
            live(actor) and actor.active and 1 or 0))
    elseif stage == "expire" and previous ~= stage then
        previous = stage
        if role == "Host" then
            assert(live(actor) and actor.active and not actor.force, "host controller missing or forced")
            actor.time = 0.1
            actor:ReceiveTick(1)
        end
    end
    if stage == "expire" and initialMail then
        local total = clearedMail(save) - initialMail
        print(string.format("%sexpire mail=%d controllers=%d\n", marker, total, #actors("theEvil_C", world)))
    end
end
LoopAsync(350, function()
    if not working then
        working = true
        ExecuteInGameThread(function()
            local ok, err = pcall(sample)
            if not ok then print(marker .. "ERROR " .. tostring(err) .. "\n") end
            working = false
        end)
    end
    return false
end)
