"""Offer Microsoft's official Visual C++ 2012 x64 redistributable if ERA needs it."""
from pathlib import Path
import ctypes
import hashlib
import os
import subprocess
import sys
import tempfile
import urllib.request

SYSTEM = Path(os.environ["SystemRoot"]) / "System32"
URL = ("https://download.microsoft.com/download/1/6/B/"
       "16B06F60-3B20-4FF2-B699-5E9B7962F9AE/VSU_4/vcredist_x64.exe")
DIGEST = "681be3e5ba9fd3da02c09d7e565adfa078640ed66a0d58583efad2c1e3cc4064"


def installed():
    return all((SYSTEM / dll).is_file() for dll in ("msvcr110.dll", "msvcp110.dll"))


def setup():
    if installed():
        return 0
    message = ("A execução de jogos requer Microsoft Visual C++ 2012 Update 4 x64. "
               "A Microsoft encerrou o suporte a essa versão. Baixar e abrir o instalador oficial? "
               "O Windows poderá pedir permissão de administrador.\n\n"
               "Games require Microsoft Visual C++ 2012 Update 4 x64, which is out of support. "
               "Download and open the official installer? Windows may ask for administrator approval.")
    if ctypes.windll.user32.MessageBoxW(None, message, "xone-native", 0x124) != 6:
        return 2
    with tempfile.TemporaryDirectory(prefix="xone-crt-") as name:
        package = Path(name) / "vcredist_x64.exe"
        with urllib.request.urlopen(URL, timeout=90) as response:
            payload = response.read(16 * 1024**2)
        if hashlib.sha256(payload).hexdigest() != DIGEST:
            raise ValueError("Unexpected Visual C++ redistributable")
        package.write_bytes(payload)
        # The Microsoft UI owns license acceptance, installation and elevation.
        verify = r"""
$ErrorActionPreference='Stop'
$env:PSModulePath=Join-Path $PSHOME 'Modules'
$file=Join-Path $PWD 'vcredist_x64.exe'
$sign=Get-AuthenticodeSignature -LiteralPath $file
if ($sign.Status -ne 'Valid' -or $sign.SignerCertificate.Subject -notmatch '(^|,\s*)O=Microsoft Corporation(,|$)') { throw 'Invalid Microsoft signature' }
$p=Start-Process -FilePath $file -ArgumentList '/install','/norestart' -Wait -PassThru
exit $p.ExitCode
"""
        subprocess.run([SYSTEM / "WindowsPowerShell/v1.0/powershell.exe",
                        "-NoProfile", "-NonInteractive", "-Command", verify], cwd=name, check=True)
    return 0 if installed() else 1


if __name__ == "__main__":
    if sys.argv[1:] == ["--probe"]:
        sys.exit(0 if installed() else 1)
    if sys.argv[1:] == ["--setup"]:
        sys.exit(setup())
    sys.exit(2)
