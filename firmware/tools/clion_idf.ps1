param(
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$IdfArgs
)

$ErrorActionPreference = 'Stop'
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue
$env:ESP_IDF_VERSION = '6.1'
$env:IDF_VERSION = '6.1.0'
$env:IDF_PATH = 'D:\ESP-IDF\.espressif\v6.1\esp-idf'
$env:IDF_TOOLS_PATH = 'C:\Espressif\tools'
$env:IDF_PYTHON_ENV_PATH = 'C:\Espressif\tools\python\v6.1\venv'
$env:IDF_COMPONENT_LOCAL_STORAGE_URL = 'file://C:\Espressif\tools'
$env:ESP_ROM_ELF_DIR = 'C:\Espressif\tools\esp-rom-elfs\20241011/'
$env:ESP_CLANG_LIBS_PATH = 'C:\Espressif\tools\esp-clang-libs\esp-21.1.3_20260408/esp-clang/lib'
$env:OPENOCD_SCRIPTS = 'C:\Espressif\tools\openocd-esp32\v0.12.0-esp32-20260703\openocd-esp32\share\openocd\scripts'
$env:OPENOCD_USB_ADAPTER_LOCATION = '1-1'
$env:IDF_CCACHE_ENABLE = '1'
$env:PYTHONUTF8 = '1'

$idfPathEntries = @(
    'C:\Espressif\tools\ccache\4.12.1\ccache-4.12.1-windows-x86_64',
    'C:\Espressif\tools\cmake\4.0.3\bin',
    'C:\Espressif\tools\dfu-util\0.11\dfu-util-0.11-win64',
    'C:\Espressif\tools\esp32ulp-elf\2.38_20240113\esp32ulp-elf\bin',
    'C:\Espressif\tools\idf-exe\1.0.3',
    'C:\Espressif\tools\ninja\1.12.1',
    'C:\Espressif\tools\openocd-esp32\v0.12.0-esp32-20260703\openocd-esp32\bin',
    'C:\Espressif\tools\xtensa-esp-elf-gdb\17.1_20260402\xtensa-esp-elf-gdb\bin',
    'C:\Espressif\tools\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin',
    "$env:IDF_PYTHON_ENV_PATH\Scripts",
    'C:\Program Files\Git\cmd'
)
$env:PATH = ($idfPathEntries -join ';') + ';' + $env:PATH

& "$env:IDF_PYTHON_ENV_PATH\Scripts\python.exe" "$env:IDF_PATH\tools\idf.py" @IdfArgs
exit $LASTEXITCODE
