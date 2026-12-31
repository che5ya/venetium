@echo off
start "" "%~dp0venetium.exe" --user-data-dir="%~dp0PlayReadyProfile" --enable-features=LegacyPlayReadyOnWinRT --enable-logging --log-file="%~dp0PlayReady.log" %*
