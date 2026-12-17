@echo off
setlocal
cd /d "%~dp0"

if not exist ".venv\Scripts\python.exe" (
    echo [1/3] Creating virtual environment...
    python -m venv .venv || goto :error
)

".venv\Scripts\python.exe" -c "import PyInstaller" >nul 2>nul
if errorlevel 1 (
    echo [2/3] Installing PyInstaller...
    ".venv\Scripts\python.exe" -m pip install -r requirements-build.txt || goto :error
) else (
    echo [2/3] PyInstaller already installed.
)

echo [3/3] Building single-file exe...
".venv\Scripts\python.exe" -m PyInstaller --noconfirm --clean --onefile --windowed --name HeiMaoPodVideoTool app.py || goto :error
if not exist "dist\HeiMaoPodVideoTool.exe" goto :error
copy /Y "README.md" "dist\README.md" >nul
echo.
echo Built: dist\HeiMaoPodVideoTool.exe (and dist\README.md)
echo Note: FFmpeg/FFprobe are NOT bundled; users must install FFmpeg themselves.
exit /b 0

:error
echo.
echo Build failed.
exit /b 1
