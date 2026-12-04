@echo off
rem Build the native Android (arm64-v8a, OpenGL ES 3.0) APK.
rem Usage: this script [debug|release] [extra Gradle args...]
rem Output: build\android\dotd-arm64-debug.apk (or -release.apk) under the dotd source directory.
setlocal
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "PROJECT=%ROOT%"
if exist "%ROOT%\dotd\android\settings.gradle" set "PROJECT=%ROOT%\dotd"

if exist "%ROOT%\toolchain\android-sdk\platforms\android-35" set "ANDROID_HOME=%ROOT%\toolchain\android-sdk"
if not defined ANDROID_HOME set "ANDROID_HOME=%ANDROID_SDK_ROOT%"
set "ANDROID_SDK_ROOT=%ANDROID_HOME%"
for /d %%D in ("%ROOT%\toolchain\android-jdk\jdk-*") do if exist "%%D\bin\java.exe" set "JAVA_HOME=%%D"

if not defined JAVA_HOME (
    echo Set JAVA_HOME to a JDK 21 installation or place one in toolchain\android-jdk.
    exit /b 1
)
if not exist "%JAVA_HOME%\bin\java.exe" (
    echo JAVA_HOME does not point to a JDK installation.
    exit /b 1
)
if not exist "%ANDROID_HOME%\platforms\android-35" (
    echo Android SDK Platform 35 not found. Set ANDROID_HOME or install it in toolchain\android-sdk.
    exit /b 1
)

set "PATH=%JAVA_HOME%\bin;%ANDROID_HOME%\platform-tools;%PATH%"

set "VARIANT=debug"
set "TASK=assembleDebug"
if /i "%~1"=="release" (
    set "VARIANT=release"
    set "TASK=assembleRelease"
    shift
) else if /i "%~1"=="debug" (
    shift
)

set "EXTRA_ARGS="
:argloop
if "%~1"=="" goto argsdone
set "EXTRA_ARGS=%EXTRA_ARGS% %1"
shift
goto argloop
:argsdone

cd /d "%PROJECT%\android" || exit /b 1
if exist "gradle\wrapper\gradle-wrapper.jar" (
    call gradlew.bat %TASK%%EXTRA_ARGS%
) else (
    where gradle.bat >nul 2>&1 || (
        echo Install Gradle 8.12 and put its bin directory on PATH.
        exit /b 1
    )
    call gradle.bat %TASK%%EXTRA_ARGS%
)
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" exit /b %RC%

set "SRC_APK=%PROJECT%\android\app\build\outputs\apk\%VARIANT%\app-%VARIANT%.apk"
set "OUT_DIR=%PROJECT%\build\android"
if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"
if not exist "%SRC_APK%" (
    echo Gradle finished without producing %SRC_APK%.
    exit /b 1
)
copy /y "%SRC_APK%" "%OUT_DIR%\dotd-arm64-%VARIANT%.apk" >nul || exit /b 1
echo.
echo Built APK: %OUT_DIR%\dotd-arm64-%VARIANT%.apk
exit /b 0
