@echo off
start "" "%~dp0venetium.exe" --user-data-dir="%~dp0PlayReadyProfile" --enable-features=LegacyPlayReadyOnWinRT %*
