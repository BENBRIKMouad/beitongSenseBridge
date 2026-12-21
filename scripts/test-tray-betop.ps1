param(
    [string]$TrayAssembly = (Join-Path (Split-Path -Parent $PSScriptRoot) "build-win\Release\BeitongSenseBridgeTray.exe")
)

# Betop KP70 UI scenarios (task T4.2): which settings the Tray shows for a Betop pad, that APEX-only
# controls stay hidden, and that switching between a Betop and an APEX pad keeps each model's values.
# Same harness as test-tray-controller-settings.ps1; run it with Windows PowerShell -STA.
$ErrorActionPreference = "Stop"
if ([Threading.Thread]::CurrentThread.ApartmentState -ne "STA") {
    throw "Run this WPF regression test with Windows PowerShell -STA."
}
$TrayAssembly = (Resolve-Path -LiteralPath $TrayAssembly).Path
Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase
# Keep the user's own Tray logs out of test runs.
$env:BEITONGSENSEBRIDGE_LOG_DIR = Join-Path ([IO.Path]::GetTempPath()) "BeitongSenseBridge-UiTests-logs"
$trayResourceAssembly = [Reflection.Assembly]::LoadFrom($TrayAssembly)
[System.Windows.Application]::ResourceAssembly = $trayResourceAssembly
$app = New-Object ApexSenseBridgeTray.App
$app.InitializeComponent()
[ApexSenseBridgeTray.Common.LocalizationManager]::Initialize("en")
[ApexSenseBridgeTray.Common.ThemeManager]::Initialize()
$flags = [Reflection.BindingFlags]"Instance,NonPublic"
$windowType = [ApexSenseBridgeTray.GameListWindow]
$managerType = [ApexSenseBridgeTray.Services.EngineSessionManager]
$manager = New-Object ApexSenseBridgeTray.Services.EngineSessionManager
$settings = New-Object ApexSenseBridgeTray.Models.TraySettings
$service = New-Object ApexSenseBridgeTray.Services.CloudGameListService
$betopType = $trayResourceAssembly.GetType("ApexSenseBridgeTray.Services.BetopControllers")
$triggerMaximum = $betopType.GetField("TriggerStrengthMaximum", [Reflection.BindingFlags]"NonPublic,Static").GetRawConstantValue()
$window = $null
function Get-Control([string]$name) { $windowType.GetField($name, $flags).GetValue($window) }
function Assert-That([bool]$condition, [string]$message) { if (-not $condition) { throw $message } }
try {
    $window = New-Object ApexSenseBridgeTray.GameListWindow -ArgumentList @(
        $service, $settings, $null, $manager, $null, $null, "settings")
    # No bridge, no real hotplug polling, no UI shown, no saved user settings.
    $windowType.GetField("controllerDetection", $flags).GetValue($window).Dispose()
    $statusMethod = $windowType.GetMethod("UpdateControllerStatus", $flags)
    $count = 0

    # 1. Betop: the four Betop settings are available, everything APEX-only is hidden.
    $statusMethod.Invoke($window, @("betop"))
    foreach ($control in @("SliderTriggerStrength", "SliderVibrationStrength", "SliderVibrationThreshold", "ChkGripVibrations")) {
        Assert-That ((Get-Control $control).IsEnabled) "Betop: $control is not available"
    }
    Assert-That ((Get-Control "SliderTriggerStrength").Maximum -eq $triggerMaximum) "Betop: wrong trigger vibration range"
    Assert-That ((Get-Control "SliderVibrationStrength").Maximum -eq 200) "Betop: grip vibration must go to 200 %"
    Assert-That ((Get-Control "PnlControllerEffects").Visibility -eq "Visible") "Betop: effects panel hidden"
    Assert-That ((Get-Control "PnlHapticThresholdSettings").Visibility -eq "Visible") "Betop: haptic threshold hidden"
    foreach ($control in @("SliderApex4GyroStrength", "SliderApex4GyroYawStrength", "TileSettingSyncLightbar",
                           "SliderLightbarBrightness", "TileSettingZoneEmulation", "TileSettingApex6Rate2kHz")) {
        Assert-That (-not (Get-Control $control).IsEnabled) "Betop: APEX-only control $control is enabled"
    }
    foreach ($control in @("PnlApex4GyroSettings", "TileSettingSyncLightbar", "RowLightbarBrightness",
                           "TileSettingZoneEmulation", "TileSettingApex6Rate2kHz", "PnlApexProfile", "TxtApexProfileLocked")) {
        Assert-That ((Get-Control $control).Visibility -ne "Visible") "Betop: APEX-only control $control is shown"
    }
    $count++

    # 2. Betop wording: the note says what trigger effects become; the model is named.
    $loc = [ApexSenseBridgeTray.Common.LocalizationManager]
    Assert-That ((Get-Control "TxtLblTriggerStrength").Text -eq $loc::Get("Loc_TriggerStrength")) "Betop: trigger label"
    Assert-That ((Get-Control "TxtLblVibrationStrength").Text -eq $loc::Get("Loc_BetopGripVibrationStrength")) "Betop: grip label"
    Assert-That ((Get-Control "TxtBetopSettingsNote").Visibility -eq "Visible") "Betop: note hidden"
    $note = $loc::Get("Loc_BetopSettingsNote")
    Assert-That ($note -match "motorized resistance" -and $note -match "trigger vibration" -and $note -match "KP70 6D" -and $note -match "KP70C1") "Betop: note does not name the models / trigger behaviour"
    Assert-That ((Get-Control "TxtControllerCalibrationStatus").Text -match "Betop KP70") "Betop: calibration status does not name the model"
    Assert-That ((Get-Control "TxtHeaderController").Text -eq "Betop KP70") "Betop: header label"
    Assert-That ((Get-Control "BtnHeaderController").Visibility -eq "Visible") "Betop: header badge hidden"
    $count++

    # 3. Betop has no picture of its own: the generic silhouette shows, no APEX photo.
    Assert-That ((Get-Control "ImgDashboardController").Visibility -ne "Visible") "Betop: an APEX picture is shown"
    Assert-That ($null -eq (Get-Control "ImgDashboardController").Source) "Betop: picture source is set"
    $count++

    # 4. Per-model values: Betop and APEX 5 never share or overwrite each other.
    $betop = $settings.GetControllerCalibration("betop")
    Assert-That ($null -ne $betop) "Betop has no per-model settings"
    $betop.TriggerStrengthPercent = 40
    $betop.VibrationStrengthPercent = 150
    $betop.HapticThresholdPercent = 20
    $betop.EnableRumble = $false
    foreach ($model in @("apex5", "betop", "apex4", "betop")) {
        $statusMethod.Invoke($window, @($model))
        if ($model -eq "betop") {
            Assert-That ((Get-Control "SliderTriggerStrength").Value -eq 40) "Betop trigger value lost after switching"
            Assert-That ((Get-Control "SliderVibrationStrength").Value -eq 150) "Betop grip value lost after switching"
            Assert-That ((Get-Control "SliderVibrationThreshold").Value -eq 20) "Betop threshold lost after switching"
            Assert-That ((Get-Control "ChkGripVibrations").IsChecked -eq $false) "Betop grip on/off lost after switching"
        } else {
            Assert-That ((Get-Control "SliderTriggerStrength").Value -eq 100) "$model picked up Betop trigger value"
            Assert-That ((Get-Control "SliderVibrationStrength").Value -eq 100) "$model picked up Betop grip value"
            Assert-That ((Get-Control "ChkGripVibrations").IsChecked -eq $true) "$model picked up Betop grip on/off"
            Assert-That ((Get-Control "TxtBetopSettingsNote").Visibility -ne "Visible") "$model shows the Betop note"
            Assert-That ((Get-Control "TxtLblTriggerStrength").Text -eq $loc::Get("Loc_TriggerStrength")) "$model kept the Betop trigger label"
            Assert-That ((Get-Control "PnlApexProfile").Visibility -eq "Visible") "$model lost the profile selector"
        }
        $count++
    }

    # 5. APEX controls are unchanged for APEX pads.
    $statusMethod.Invoke($window, @("apex4"))
    Assert-That ((Get-Control "SliderApex4GyroStrength").IsEnabled) "APEX 4 gyro disabled"
    $statusMethod.Invoke($window, @("apex5"))
    Assert-That ((Get-Control "TileSettingZoneEmulation").IsEnabled) "APEX 5 zone emulation disabled"
    $count++

    # 6. Every Betop string exists in every language (English text where not translated).
    $keys = @("Loc_BetopModelFamily", "Loc_BetopGripVibrationStrength",
              "Loc_BetopSettingsNote", "Loc_ControllerTestBetopNote")
    foreach ($language in $loc::SupportedLanguages) {
        $loc::SetLanguage($language)
        foreach ($key in $keys) {
            $text = $loc::Get($key)
            Assert-That ($text -ne $key -and -not [string]::IsNullOrWhiteSpace($text)) "$key is missing for $language"
        }
        $count++
    }
    $loc::SetLanguage("en")
    Write-Output "PASS: $count Betop settings/visibility UI scenarios; no user settings written."
} finally {
    if ($window) { $window.Close() }
    ([Threading.Timer]$managerType.GetField("healthTimer", $flags).GetValue($manager)).Dispose()
    $app.Shutdown()
}
