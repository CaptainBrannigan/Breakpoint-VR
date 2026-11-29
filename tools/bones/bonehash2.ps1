# CRC32 of generated HumanIK-style bone names against the skeleton records' ids; merges with the string matches.
param([string]$Records, [string]$Known, [string]$Out)
Add-Type -TypeDefinition @"
using System;
public static class H2 {
    static uint[] table;
    static H2() {
        table = new uint[256];
        for (uint i = 0; i < 256; i++) { uint c = i; for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1; table[i] = c; }
    }
    public static uint Crc(string s) { uint c = 0xFFFFFFFFu; foreach (char x in s) c = table[(c ^ (byte)x) & 0xFF] ^ (c >> 8); return c ^ 0xFFFFFFFFu; }
}
"@
$ids = @{}
$parent = @{}
foreach ($line in Get-Content $Records) {
    $f = $line -split '\s+'
    if ($f.Count -lt 9) { continue }
    $ids[[Convert]::ToUInt32($f[8] + $f[7], 16)] = [int]$f[0]
    $parent[[int]$f[0]] = [Convert]::ToInt32($f[1], 16)
}
$names = New-Object System.Collections.Generic.HashSet[string]
$centre = 'Reference','Root','Hips','Pelvis','Spine','Spine0','Spine1','Spine2','Spine3','Spine4','Neck','Neck1','Neck2','Head','HeadEnd','Head_End','HeadTop','HeadTop_End','Jaw','JawEnd','Chin','Tongue','Tongue1','Tongue2','Tongue3','UpperLip','LowerLip','Nose','NoseTip','Forehead','Camera','CameraBone','Camera_Head','HeadCamera','Eyes','LookAt','Aim','Weapon','Weapon_Root','WeaponRoot','Wep_Root','Gun','Mover','Trajectory','Motion','Hips_Mover','COG','Ik_Hips','Ik_Spine0','Ik_Spine2','Ik_Head','Ik_Root','Ik_Neck','Prop_Head','Prop_Back','Prop_Chest','Prop_Hips','Prop_Spine','Holster_Chest','Holster_Back','Holster_Hips','Holster_Hip','Holster_Thigh','Holster_Leg','Holster_Spine','Holster_Pistol','Holster_Rifle','Backpack','Helmet','Hat','Glasses','Goggles','Mask','Hood','Hair','Beard','Tie','Belt','Vest','Collar','HeadGear','Headwear'
foreach ($n in $centre) { [void]$names.Add($n) }
$parts = 'UpLeg','Leg','Foot','ToeBase','Toe','ToeEnd','UpLegRoll','UpLegRoll1','UpLegRoll2','LegRoll','LegRoll1','LegRoll2','Knee','Ankle','Heel','Shoulder','Arm','ArmRoll','ArmRoll1','ArmRoll2','ForeArm','ForeArmRoll','ForeArmRoll1','ForeArmRoll2','Elbow','Wrist','Hand','HandEffector','Eye','EyeLid','EyeLidUp','EyeLidDown','UpperEyeLid','LowerEyeLid','EyeBrow','Brow','Cheek','Ear','LipCorner','Clavicle','Scapula','Breast','Buttock','Thigh','Calf','Shin','Bicep','Tricep','UpperArm','LowerArm','Knee_Helper','Elbow_Helper','Pocket','Holster','Pouch','Strap','Mag','Magazine','Grenade','Knife','Pistol','Sidearm'
$fingers = 'Thumb','Index','Middle','Ring','Pinky'
foreach ($side in 'Left','Right','L','R','Left_','Right_','L_','R_') {
    foreach ($p in $parts) { [void]$names.Add("$side$p"); foreach ($k in 0..4) { [void]$names.Add("$side$p$k") } }
    foreach ($fi in $fingers) {
        foreach ($k in 0..5) { [void]$names.Add("${side}Hand$fi$k"); [void]$names.Add("${side}InHand$fi"); [void]$names.Add("${side}$fi$k"); [void]$names.Add("${side}Hand${fi}Effector") }
        [void]$names.Add("${side}Hand$fi"); [void]$names.Add("${side}HandEffector$fi")
    }
    foreach ($p in 'Hand','Wrist','Elbow','Shoulder','Hip','Knee','Ankle','Toe','HandMiddle','Foot','Leg','Arm') {
        [void]$names.Add("Ik_$side$p"); [void]$names.Add("Prop_$side$p"); [void]$names.Add("Holster_$side$p"); [void]$names.Add("IK_$side$p")
    }
}
foreach ($pre in 'Holster_','Prop_','Ik_','Socket_','Attach_','Dummy_','Helper_') {
    foreach ($n in $centre) { [void]$names.Add("$pre$n") }
}
$found = @{}
foreach ($line in Get-Content $Known) { $f = $line.Trim() -split '\s+', 3; if ($f.Count -ge 3) { $found[[int]$f[0]] = $f[2] } }
$new = 0
foreach ($n in $names) {
    foreach ($v in @($n, $n.ToLowerInvariant())) {
        $h = [H2]::Crc($v)
        if ($ids.ContainsKey($h) -and -not $found.ContainsKey($ids[$h])) { $found[$ids[$h]] = $v; $new++ }
    }
}
"candidates: $($names.Count), new names: $new, total named: $($found.Count)"
$found.GetEnumerator() | Sort-Object Name | ForEach-Object { "{0,4} (parent {1,4}) {2}" -f $_.Name, $parent[$_.Name], $_.Value } | Set-Content $Out
Get-Content $Out
