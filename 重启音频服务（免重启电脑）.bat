@echo off
chcp 65001 >nul
title 重启 Windows 音频服务（免重启电脑刷新 VB-CABLE）

:: 检查管理员权限，若非管理员则通过系统标准 UAC 申请提权
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo 正在申请管理员权限以重启 Windows 音频服务...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)

echo ========================================================
echo   正在重启 Windows 音频服务（安装 VB-CABLE 后免重启电脑）
echo   提示：重启期间音乐会中断 2-3 秒，属于正常现象。
echo ========================================================
echo.

echo [1/4] 停止 Windows Audio (Audiosrv)...
net stop Audiosrv /y >nul 2>&1

echo [2/4] 停止 Windows Audio Endpoint Builder...
net stop AudioEndpointBuilder /y >nul 2>&1

timeout /t 1 /nobreak >nul

echo [3/4] 启动 Windows Audio Endpoint Builder...
net start AudioEndpointBuilder >nul 2>&1

echo [4/4] 启动 Windows Audio (Audiosrv)...
net start Audiosrv >nul 2>&1

timeout /t 2 /nobreak >nul
echo.
echo ========================================================
echo   音频服务重启完成！正在检测 VB-CABLE 虚拟声卡...
echo ========================================================

powershell -NoProfile -Command "$d = Get-CimInstance Win32_SoundDevice | Where-Object { $_.Name -match 'VB-Audio|Virtual Cable' }; if ($d) { Write-Host '  [结果] 已检测到 VB-CABLE 虚拟声卡，现在无需重启电脑即可使用！' -ForegroundColor Green } else { Write-Host '  [结果] 暂未检测到 VB-CABLE。如刚安装完仍看不到，请尝试重启一次电脑。' -ForegroundColor Yellow }"

echo.
echo 提示：如果音乐软件之前开着，请重新点击播放或重开一次音乐软件。
echo.
pause
