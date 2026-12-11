@echo off
setlocal
where py >nul 2>nul
if not errorlevel 1 goto launcher
where python3 >nul 2>nul
if not errorlevel 1 goto python3
where python >nul 2>nul
if not errorlevel 1 goto python
echo Python 3 is required to generate DOSBox-X-NN build identity. 1>&2
exit /b 1
:launcher
py -3 "%~dp0..\tools\generate_nn_build_info.py" %*
exit /b %errorlevel%
:python3
python3 "%~dp0..\tools\generate_nn_build_info.py" %*
exit /b %errorlevel%
:python
python "%~dp0..\tools\generate_nn_build_info.py" %*
exit /b %errorlevel%
