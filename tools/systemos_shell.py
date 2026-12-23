# SPDX-License-Identifier: BSD-3-Clause
"""Prepare the original Xbox One dashboard, Guide and Settings from the user's own console image.

Reads C, X/Apps and Y/Apps of an extracted SystemOS image (never the user or settings
partitions) and writes <console root>/systemos, whose dashboard, guide and settings folders are
development packages for the current user. Every package file is proven against its
Microsoft block map. The frameworks that this PC may lack join each package folder, so nothing
is signed and no certificate is needed; VCLibs and .NET Native come from the Microsoft
packages installed on this PC. Only two things change: the package manifests and two import
names in the copy of the launch server. The compositor folder holds the console's own system
compositor and the libraries around it, which xone-native loads to draw everything in its one
window. stage.tsv records every SHA-256.
"""
import argparse
import array
import base64
import ctypes
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import sys
import uuid
import xml.etree.ElementTree as ET

from winrt_metadata import Metadata, provider_table

SOURCE = "Xbox.Dashboard_2111.0.2109.24002_x64__8wekyb3d8bbwe"
MICROSOFT = "CN=Microsoft Corporation, O=Microsoft Corporation, L=Redmond, S=Washington, C=US"
PUBLISHER_ID = "8wekyb3d8bbwe"
PROVIDER = "xone_shell_provider.dll"
# Microsoft block map of each package in this build (SHA-256): every package file is proven against it.
BLOCK_MAPS = {
    "Xbox.Dashboard":
        "c6492dec96ca4c967fbfee8b31ac7577827ec667de385b75a1661d58513d298a",
    "Xbox.Guide":
        "5c070b3f197697a69bff2258564f68d190492a8a9e87b8036cbb9270d44fd5ae",
    "Microsoft.Xbox.Services":
        "4dacc2033e0f5364b3ca6001ef5abaf75ffea3fc715b61c8740aed39c903a3c8",
    "Xbox.Shell.Framework":
        "39d7d73336f55954d0a9263741b7c49f409b5761e9490cbc9286a4bce53ead12",
    "Xbox.Settings":
        "06f8ae2be10b0553328454459f2bbea7d520b3a771a07365b1c52cd1bb0d387d",
    "Microsoft.UI.Xaml.2.6":
        "30b0a43247dd3208b77d80de0f834274b8296c7cf431ed9712562ec36863ae47",
}
DASHBOARD = "Xbox.Dashboard"
CONSOLE_FRAMEWORKS = ("Microsoft.Xbox.Services", "Xbox.Shell.Framework")  # they exist only on the console
CONTROLS = "Microsoft.UI.Xaml.2.6"  # public, but Windows installs it only with an application from the Store
# Folder of each application and the frameworks that join it. compositor_application.cpp has the same list.
APPLICATIONS = {
    "dashboard": (DASHBOARD, CONSOLE_FRAMEWORKS),
    "guide": ("Xbox.Guide", CONSOLE_FRAMEWORKS),
    "settings": ("Xbox.Settings", (*CONSOLE_FRAMEWORKS, CONTROLS)),
}
# Console DLLs that work without console services, and the closure of what they load.
ORIGINAL_CLASSES = {
    "xboxui.api.dll": ["Windows.Xbox.ApplicationModel.ApplicationManagement", "Windows.Xbox.UI.ViewManagement.InputPaneInternal"],
    "xbox.shell.onestoreservices.dll": ["Windows.Xbox.Shell.OneStoreServices." + name for name in (
        "Catalog.AlternateIdLookupRequest", "Catalog.HydrationRequest", "Catalog.HydrationStatics",
        "Catalog.SuggestionRequest", "Catalog.Utilities.ImageSelector", "Collections.CollectionRequest", "Collections.ProductSkuId",
        "Ratings.RatingsRequest")]}
# The console's settings and utilities. The provider loads this library, because it answers what the library asks
# the kernel (provider_state.cpp), and hands out the original classes. Its classes for kiosk mode, for installations
# and for system updates are not here: they only pass calls on to services, and Windows would answer with the
# user's own. Nor is OneCoreSettings.CapabilitySettings, which would reach this Windows' own camera and microphone permissions.
SHELL_LIBRARY = "xbox.shell.api.dll"
SHELL_CLASSES = ["Windows.Xbox." + group + name for group, names in {
    "Audio.": "BackgroundNowPlayingSession SoundClip",
    "Shell.Wnf.": "WnfManager",
    "System.Internal.": "Accessories.FirmwareProperties OneCoreSettings.AdvertisingId OneCoreSettings.SmartScreenFilter "
        "Accessibility.AccessibilityPromptProperties Accessibility.HighContrastProperties "
        "Accessibility.MagnifierProperties Accessibility.NarratorProperties BluRay.BluRayProperties Console.ConsoleProperties "
        "ConsoleStreaming Display.DisplayProperties Experimentation.ExperimentationProperties Input.ControllerSignInProperties "
        "Input.ProgrammableKeyProperties Installer.InstallerProperties Licenses.LicenseManager "
        "LiveSettings.LiveSettingGenerics Media.CaptureProperties Mouse.MouseProperties Notifications.NotificationProperties "
        "Permissions.SystemProperties Sound.AudioSettings Sound.ChatProperties Sound.GamepadAudio Sound.SoundProperties "
        "Sound.VolumeProperties UserSettings.UserSettings XConfig.XConfigProperties",
    "System.Internal.Interop.": "AudioUtil BroadcastUtil ConnectedStorageSpaceUtil ContentUpdateUtil GamingTelemetryUtil "
        "ServiceClientUtil SpeechUtil SystemConfigUtil ThemeUtil TraceLoggingDynamicProvider WnfUtil XamlUtil XblGameSaveUtil",
}.items() for name in names.split()]
# What that library asks in turn from services that run only on a console: the provider answers.
SHELL_SERVICES = ["Windows.Xbox." + name for name in (
    "Graphics.Display.Internal.DisplayManager", "Shell.DataCacheClient.ProductsDataCacheClient",
    "System.Internal.Console.ConsoleName", "System.Internal.Console.ConsoleRegion",
    "System.Internal.Interop.UpdateManager", "System.Internal.Mouse.MouseDetection", "System.Internal.Permissions.NotificationPolicies")]
# Classes of Windows itself that a console opens to its own applications. Windows refuses them to the registered
# copies, and they would reach the accounts of the user's Windows, so the provider answers.
SYSTEM_SERVICES = ["Windows.System.Internal.UserManager"]
ORIGINAL_SUPPORT = ("consoleglobalization.dll", "etwplus.dll", "gamingtelemetry.dll", "xamapi.dll", "xboxfrontpanel.dll",
                    "werxbox.dll", "xboxlivetitleid.dll", "xcrdapi.dll", "xfp.dll")
# Classes the compositor owns. The provider connects to the original objects in its process, and the
# console's own marshaling library carries the calls (console_proxy.h has the same list).
COMPOSITOR_OWNED = ["Windows.Xbox.XboxUI.Chrome.ApplicationManagementServer"] + [
    "Windows.Xbox.ApplicationModel." + name for name in ("BackstackManager", "GuideManager", "StartViewManager")] + [
    "Windows.Xbox.UI.Internal.TCUIStateManager"]
LAUNCH_PROXY = "xosproxy.dll"
PROXY_HASH = "13805f5767685991f4ba0a6f4014c4bfe91e7c8b4835e0eb4d6fbac65209ffda"
SERVER_LIBRARY = "XboxUI.Chrome.dll"
SERVER_HASH = "ad108ce22735e60674317a538683d37b4fbfb0db5215ceb98015c265b0eb3cb8"
# Console contracts Windows lacks; the copy imports them from the provider instead.
SERVER_CONTRACTS = (b"api-ms-win-rtcore-navigation-l1-1-0.dll", b"api-ms-win-coreui-secruntime-l1-1-0.dll")
FONTS = ("SegXbox2Sym.ttf", "segxsym.ttf")
# The system compositor is the launch server's own library. The host relies on internal offsets of
# it and of these libraries, so each must be exactly this build: name here, console name, SHA-256.
COMPOSITOR_LIBRARIES = {
    "CoreShell.dll": ("CoreShell.dll", "da6390c0a40a582727363a2185a5c7b5705b2c60a03713d51f1deac5a71bdca4"),
    "Windows.Shell.ServiceHostBuilder.dll": ("Windows.Shell.ServiceHostBuilder.dll", "5e07847095fde0eea77dada26f8d1302a074a32b0a8c6f949725663d0ae99bca"),
    "WindowManagement.dll": ("WindowManagement.dll", "bbea3b8645d4367a534c490f3f7c09d33af98ad4109d9826564ae8782999b6ea"),
    "WindowManagementAPI.dll": ("WindowManagementAPI.dll", "cbd9767919ff29bc76570ecab2c005f683c3aafc47ce89b01e52414335913e60"),
    "ActivationClient.dll": ("ActivationClient.dll", "d20e8fbef577f64fcbb24c5fa313db800a701a96a91bf12f5ffedad42dde3df0"),
    "Windows.Internal.ShellCommon.dll": ("Windows.Internal.ShellCommon.dll", "226e5874c39008a80588a60a1a432e53d80a56c803ff8c5fafd8e9a5f2084fd6"),
    "CoreShellAPI.dll": ("CoreShellAPI.dll", "c3b26dfcca2bd9f235c3714fb7ff64a343c3a4aa9e897b3efca5fd84d9972618"),
    # Under another name, because Windows' own libraries must keep finding theirs.
    "ConsoleCoreUI.dll": ("CoreUIComponents.dll", "46730f28489034c38f20ea73609fe8ee358555f9a4b6e8e9eab0599d0598fc70"),
}
COMPOSITOR_CLASS = re.compile(rb"W\0i\0n\0d\0o\0w\0s\0\.\0(?:[A-Za-z0-9_.]\0)+")
COMPOSITOR_IMAGES = ("cursor_*.png", "HC_*.png", "*_splash.png")
BLOCK = 65536
CLASS_NAME = re.compile(rb"W\0i\0n\0d\0o\0w\0s\0\.\0X\0b\0o\0x\0\.\0(?:[A-Za-z0-9_.]\0)+")


def _matches(data, hashes):
    return len(hashes) == (len(data) + BLOCK - 1) // BLOCK and all(
        base64.b64encode(hashlib.sha256(data[i * BLOCK:(i + 1) * BLOCK]).digest()).decode() == h for i, h in enumerate(hashes))


def _checksum(data):
    padded = bytes(data) + b"\0" * (len(data) & 1)
    total = sum(array.array("H", padded))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return total


def restore_file(data, hashes):
    """Package bytes of an installed file, or None when they cannot be proven.

    The console installer stamps code-integrity catalog fields into PE headers. The stamp is
    removed from a copy, which counts only if every block matches the package block map.
    """
    if _matches(data, hashes):
        return data
    if data[:2] != b"MZ":
        return None
    b = bytearray(data)
    size = len(b)
    pe = struct.unpack_from("<I", b, 60)[0]
    optional = pe + 24
    wide = struct.unpack_from("<H", b, optional)[0] == 0x20B
    directories = optional + (112 if wide else 96)
    table = optional + struct.unpack_from("<H", b, pe + 20)[0]
    sections = [struct.unpack_from("<IIII", b, table + 40 * i + 8) for i in range(struct.unpack_from("<H", b, pe + 6)[0])]
    config = struct.unpack_from("<I", b, directories + 80)[0]
    offset = next((config - va + raw for virtual, va, stored, raw in sections if va <= config < va + max(virtual, stored)), None)
    if config and offset and struct.unpack_from("<I", b, offset)[0] >= (0xA0 if wide else 0x68):
        integrity = offset + (0x94 if wide else 0x5C)  # IMAGE_LOAD_CONFIG_CODE_INTEGRITY
        b[integrity:integrity + 12] = bytes(12)
    start, length = struct.unpack_from("<II", b, directories + 32)  # attribute certificates
    candidates = [(start, length)]
    if length and start + length != size:
        candidates = [(0, 0)]
        for at in range(max(size - BLOCK, 0) & ~7, size - 8, 8):
            certificate, revision, kind = struct.unpack_from("<IHH", b, at)
            if revision == 0x200 and kind == 2 and at + ((certificate + 7) & ~7) == size:
                candidates.append((at, size - at))
    for candidate in candidates:
        struct.pack_into("<II", b, directories + 32, *candidate)
        struct.pack_into("<I", b, optional + 64, 0)
        for checksum in (_checksum(b) + size, 0):
            struct.pack_into("<I", b, optional + 64, checksum & 0xFFFFFFFF)
            if _matches(b, hashes):
                return bytes(b)
    return None


def restore_package(source, target):
    block_map = (source / "AppxBlockMap.xml").read_bytes()
    if hashlib.sha256(block_map).hexdigest() != BLOCK_MAPS[source.name]:
        raise SystemExit("unknown revision of " + source.name)
    restored = 0
    for entry in ET.fromstring(block_map):
        name = Path(entry.attrib["Name"].replace("\\", "/"))
        hashes = [block.attrib["Hash"] for block in entry if block.tag.endswith("}Block")]
        original = (source / name).read_bytes()
        data = restore_file(original, hashes)
        if data is None:
            raise SystemExit(f"{source.name}/{name.as_posix()} does not match its Microsoft block map")
        restored += data is not original
        (target / name).parent.mkdir(parents=True, exist_ok=True)
        (target / name).write_bytes(data)
    return restored


def required_classes(folders, metadata):
    names = set()
    for folder in folders:
        for path in folder.rglob("*"):
            if path.suffix.lower() in (".dll", ".exe", ".winmd"):
                names.update(m.group().decode("utf-16le") for m in CLASS_NAME.finditer(path.read_bytes()))
    return sorted(n for n in names if metadata.types.get(n, {}).get("kind") == "class")


def merge_framework(framework, target, own=()):
    """Copy a proven framework into a package folder and return its class registrations.

    The index of each console application already holds the resources of the console's frameworks.
    The provider loads the index of any other one from <framework>.pri. Files the package
    brings itself (`own`) come before the framework's, as in a console's package graph.
    """
    text = (framework / "AppxManifest.xml").read_text("utf-8-sig")
    alone = {"AppxManifest.xml", *re.findall(r"<Logo>(.*?)</Logo>", text)}  # they only describe the framework
    for path in sorted(p for p in framework.rglob("*") if p.is_file()):
        name = path.relative_to(framework)
        if name.as_posix() in alone or (name.as_posix() == "resources.pri" and framework.name in CONSOLE_FRAMEWORKS):
            continue
        if name.as_posix() == "resources.pri":
            name = Path(framework.name + ".pri")
        copy = target / name
        if not copy.exists():
            copy.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, copy)
        elif name.as_posix() not in own and copy.read_bytes() != path.read_bytes():
            raise SystemExit(f"{framework.name}/{name.as_posix()} differs from the package's own file")
    servers = re.findall(r'<Extension Category="windows\.activatableClass\.inProcessServer">.*?</Extension>', text, re.S)
    return [server for server in servers if re.search(r"<Path>(.*?)</Path>", server).group(1) not in own]


def launch_server_library(data):
    """Copy of the original launch server whose two console-only imports name the provider."""
    if hashlib.sha256(data).hexdigest() != SERVER_HASH:
        raise SystemExit(f"{SERVER_LIBRARY} is not the supported build")
    for contract in SERVER_CONTRACTS:
        if data.count(contract) != 1:
            raise SystemExit(f"unexpected imports in {SERVER_LIBRARY}")
        data = data.replace(contract, PROVIDER.encode().ljust(len(contract), b"\0"))
    return data


def package_manifest(text, routes, servers=(), frameworks=CONSOLE_FRAMEWORKS):
    """Development manifest: merged frameworks, class routes and no reach outside the package."""
    for name in frameworks:
        text, found = re.subn(r'\s*<PackageDependency Name="%s" [^>]*>' % re.escape(name), "", text)
        if found != 1:
            raise ValueError("unexpected package manifest")
    # windowscapabilities require a Windows-signed package. Without the others the app container
    # has no network and no access to the user's files, microphone, location or controller settings.
    text = re.sub(r"\s*<wincap:Capability [^>]*/>", "", text)
    text = re.sub(r'\s*<DeviceCapability Name="(?:microphone|location)" */>', "", text)
    text = re.sub(r'\s*<rescap:Capability Name="xboxAccessoryManagement" */>', "", text)
    text = re.sub(r"\s*<uap:ApplicationContentUriRules>.*?</uap:ApplicationContentUriRules>", "", text, flags=re.S)
    text = re.sub(r'\s*<(?:uap:)?Capability Name="(?:privateNetworkClientServer|internetClient|internetClientServer|removableStorage|videosLibrary)" */>', "", text)
    # The console's protocols and file types must not be offered by this Windows.
    text = re.sub(r"\s*<Extensions>(?:(?!</Extensions>).)*</Extensions>(?=\s*</Application>)", "", text, flags=re.S)
    end = "\n  </Extensions>\n"
    if text.count(end) != 1 or MICROSOFT not in text:
        raise ValueError("unexpected package manifest")
    entries = ["    " + server + "\n" for server in servers]
    for path, classes in sorted(routes.items()):
        names = "".join(f'<ActivatableClass ActivatableClassId="{c}" ThreadingModel="both" />' for c in classes)
        entries.append(f'    <Extension Category="windows.activatableClass.inProcessServer"><InProcessServer><Path>{path}</Path>'
                       f"{names}</InProcessServer></Extension>\n")
    return text.replace(end, "\n" + "".join(entries) + end[1:])


def _resource(package, name, value):
    if not value.startswith("ms-resource:"):
        return value
    path = value[12:].lstrip("/")
    path = path if "/" in path else "Resources/" + path
    buffer = ctypes.create_unicode_buffer(1024)
    source = "@{%s?ms-resource://%s/%s}" % ((package / "resources.pri").resolve(), name, path)
    return buffer.value if ctypes.windll.shlwapi.SHLoadIndirectString(source, buffer, 1024, None) == 0 else name


def _image(package, reference, images, tag):
    if not reference:
        return ""
    path = package / reference.replace("\\", "/")
    found = [path] if path.is_file() else []
    if path.parent.is_dir():
        found += [f for f in path.parent.iterdir() if f.name.lower().startswith(path.stem.lower() + ".") and
                  f.suffix.lower() == path.suffix.lower() and "contrast" not in f.name.lower()]
    if not found:
        return ""
    name = tag + path.suffix.lower()
    shutil.copyfile(max(found, key=lambda f: f.stat().st_size), images / name)
    return name


def system_application(package, title, images):
    """One provider.cpp catalog row for a system package, or None without a visible application."""
    text = (package / "AppxManifest.xml").read_text("utf-8-sig", "replace")
    elements = {}
    for element in ET.fromstring(text).iter():
        elements.setdefault(element.tag.rsplit("}", 1)[-1], element)
    identity = elements["Identity"].attrib
    visual, application = elements.get("VisualElements"), elements.get("Application")
    if visual is None or application is None or identity["Publisher"] != MICROSOFT:
        return None
    attribute = lambda element, *names: next((element.attrib[n] for n in names if element is not None and n in element.attrib), "")
    protocols = sorted({match.lower() for match in re.findall(r'<(?:\w+:)?Protocol\s[^>]*?Name="([^"]+)"', text)})
    clean = lambda value: re.sub(r"\s+", " ", value or "").strip()
    name = identity["Name"]
    family, live = f"{name}_{PUBLISHER_ID}", elements.get("XboxLive")
    title = int(attribute(live, "TitleId") or "0", 16) or title
    color = attribute(visual, "BackgroundColor")
    color = int("ff" + color[1:], 16) if re.fullmatch("#[0-9a-fA-F]{6}", color) else 0xFF107C10
    version = [int(x) for x in identity["Version"].split(".")]
    tag, square = re.sub(r"\W", "_", name), attribute(visual, "Logo", "Square150x150Logo")
    return [family + "!" + application.attrib["Id"], family,
            f"{name}_{identity['Version']}_{identity.get('ProcessorArchitecture', 'neutral')}__{PUBLISHER_ID}",
            clean(_resource(package, name, attribute(visual, "DisplayName"))),
            clean(_resource(package, name, elements["PublisherDisplayName"].text)),
            clean(_resource(package, name, attribute(visual, "Description"))),
            _image(package, square, images, tag + "_logo"),
            # The console calls its large square art WideLogo.
            _image(package, attribute(elements.get("DefaultTile"), "Square310x310Logo") or square, images, tag + "_wide"),
            _image(package, attribute(visual, "SmallLogo", "Square44x44Logo"), images, tag + "_small"),
            _image(package, attribute(elements.get("SplashScreen"), "Image"), images, tag + "_splash"),
            color, title, uuid.uuid5(uuid.NAMESPACE_URL, "xone-native:local-content:" + family),  # local, not a store identifier
            attribute(live, "PrimaryServiceConfigId") or uuid.UUID(int=0), 0, 0,
            version[0] << 48 | version[1] << 32 | version[2] << 16 | version[3], 0, int('AppListEntry="none"' not in text),
            " ".join(protocols)]


def system_catalog(image, folder):
    images = folder
    images.mkdir(parents=True)
    rows = []
    for partition in "XY":
        apps = image / partition / "Apps"
        titles = {}
        for match in re.finditer(r"<Package\s[^>]*>", (apps / "packages.xml").read_text("utf-8-sig")):
            values = dict(re.findall(r'(\w+)="([^"]*)"', match.group()))
            titles[values.get("RootDirectory", "").lower()] = int(values.get("TitleId", "0"), 16)
        for package in sorted(apps.iterdir()):
            if (package / "AppxManifest.xml").is_file():
                try:
                    row = system_application(package, titles.get(package.name.lower(), 0), images)
                except (ET.ParseError, KeyError, ValueError) as error:
                    print(f"skipped {package.name}: {error!r}", file=sys.stderr)
                    continue
                if row:
                    rows.append("\t".join(map(str, row)))
    (folder / "system.tsv").write_text("\n".join(rows) + "\n", "utf-8", newline="\n")
    return len(rows)


def compositor_classes(library, metadata):
    """Console-only classes the compositor names, except those it serves itself."""
    names = {m.group().decode("utf-16le") for m in COMPOSITOR_CLASS.finditer(library)}
    return sorted(n for n in names if metadata.types.get(n, {}).get("kind") == "class" and "XboxUI.Chrome" not in n and
                  n.startswith(("Windows.Xbox", "Windows.Internal", "Windows.System.Internal")))


def compositor(system32, server, metadata, applications, target):
    """The compositor, its libraries, its pictures and what the provider answers for it."""
    (target / "img").mkdir(parents=True)
    (target / "catalog").mkdir()
    for name, (source, expected) in COMPOSITOR_LIBRARIES.items():
        data = (system32 / source).read_bytes()
        if hashlib.sha256(data).hexdigest() != expected:
            raise SystemExit(f"{source} is not the supported build")
        (target / name).write_bytes(data)
    (target / SERVER_LIBRARY).write_bytes(server)
    for name in ORIGINAL_SUPPORT:
        shutil.copyfile(system32 / name, target / name)
    for pattern in COMPOSITOR_IMAGES:
        for path in system32.glob(pattern):
            shutil.copyfile(path, target / "img" / path.name)
    table, _ = provider_table(metadata, compositor_classes(server, metadata))
    (target / "provider.tbl").write_text(table, "utf-8", newline="\n")
    # The launch server looks up here what the dashboard asks it to open.
    shutil.copyfile(applications, target / "catalog/system.tsv")


def write_record(stage):
    lines = ["xone-native-systemos-stage\t9", "source\t" + SOURCE]
    for path in sorted(p for p in stage.rglob("*") if p.is_file()):
        data = path.read_bytes()
        lines.append(f"file\t{hashlib.sha256(data).hexdigest()}\t{len(data)}\t{path.relative_to(stage).as_posix()}")
    (stage / "stage.tsv").write_text("\n".join(lines) + "\n", "utf-8", newline="\n")
    return len(lines) - 2


def application(package, frameworks, system32, metadata, target):
    """One original application as a development package; returns how many classes the provider answers."""
    restore_package(package, target)
    own = {path.relative_to(target).as_posix() for path in target.rglob("*") if path.is_file()}
    servers = [server for framework in frameworks for server in merge_framework(framework, target, own)]
    original = {c for classes in ORIGINAL_CLASSES.values() for c in classes} | set(COMPOSITOR_OWNED + SHELL_CLASSES)
    required = sorted({*required_classes([package, *frameworks], metadata), *SHELL_SERVICES, *SYSTEM_SERVICES})
    table, provided = provider_table(metadata, [c for c in required if c not in original])
    routes = dict(ORIGINAL_CLASSES, **{PROVIDER: provided + COMPOSITOR_OWNED + SHELL_CLASSES})
    manifest = target / "AppxManifest.xml"
    manifest.write_text(package_manifest(manifest.read_text("utf-8-sig"), routes, servers, [f.name for f in frameworks]), "utf-8")
    table += "".join(f"O\t{name}\n" for name in SHELL_CLASSES)
    (target / "provider.tbl").write_text(table, "utf-8", newline="\n")
    for name in (*ORIGINAL_CLASSES, SHELL_LIBRARY, *ORIGINAL_SUPPORT, LAUNCH_PROXY):
        shutil.copyfile(system32 / name, target / name)
    (target / "en-US").mkdir(exist_ok=True)  # the only language the console image has its messages in
    shutil.copyfile(system32 / "en-US" / (SHELL_LIBRARY + ".mui"), target / "en-US" / (SHELL_LIBRARY + ".mui"))
    (target / "Media/Audio").mkdir(parents=True, exist_ok=True)  # the navigation sounds, which that library plays
    for sound in sorted((system32.parent / "Media/audio").glob("*.raw")):
        shutil.copyfile(sound, target / "Media/Audio" / sound.name)
    return len(provided)


def prepare(image, root):
    system32, apps = image / "C/Windows/System32", image / "Y/Apps"
    dashboard = apps / DASHBOARD
    identity = re.search(r"<Identity [^>]*>", (dashboard / "AppxManifest.xml").read_text("utf-8-sig")).group()
    if f'Version="{SOURCE.split("_")[1]}"' not in identity or MICROSOFT not in identity:
        raise SystemExit("this preparation supports only " + SOURCE)
    stage, work, final = root / "systemos.new", root / "systemos.work", root / "systemos"
    for path in (stage, work):
        shutil.rmtree(path, ignore_errors=True)
        path.mkdir(parents=True)
    try:
        proxy = (system32 / LAUNCH_PROXY).read_bytes()
        if hashlib.sha256(proxy).hexdigest() != PROXY_HASH:
            raise SystemExit(f"{LAUNCH_PROXY} is not the supported build")
        for name in {name for _, frameworks in APPLICATIONS.values() for name in frameworks}:
            restore_package((image / "X/Apps" if name == CONTROLS else apps) / name, work / name)
        metadata = Metadata(sorted((system32 / "WinMetadata").glob("*.winmd")) +
                            sorted((apps / "XboxPurchaseHost/WinMetadata").glob("*.winmd")))
        provided = {name: application(apps / name, [work / f for f in frameworks], system32, metadata, stage / folder)
                    for folder, (name, frameworks) in APPLICATIONS.items()}
        target = stage / "dashboard"
        server = launch_server_library((system32 / SERVER_LIBRARY).read_bytes())
        applications = system_catalog(image, target / "catalog")
        for folder in APPLICATIONS:
            if folder != "dashboard":
                shutil.copytree(target / "catalog", stage / folder / "catalog")
        compositor(system32, server, metadata, target / "catalog/system.tsv", stage / "compositor")
        (stage / "compositor" / LAUNCH_PROXY).write_bytes(proxy)
        (stage / "fonts").mkdir()
        for name in FONTS:
            shutil.copyfile(image / "C/Windows/Fonts" / name, stage / "fonts" / name)
        files = write_record(stage)
        old = root / "systemos.old"
        shutil.rmtree(old, ignore_errors=True)
        if final.exists():
            for font in (final / "fonts").glob("*.ttf"):  # still loaded when a session was ended by force
                while ctypes.windll.gdi32.RemoveFontResourceExW(str(font), 0, None):
                    pass
            final.rename(old)
        stage.rename(final)
        shutil.rmtree(old, ignore_errors=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)
        shutil.rmtree(stage, ignore_errors=True)
    print(f"{SOURCE}: {files} files, provided classes {provided}, "
          f"{applications} system applications -> {final}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", type=Path, help="extracted SystemOS folder that holds C, X and Y")
    default = os.environ.get("XONE_NATIVE_HOME") or Path(os.environ.get("LOCALAPPDATA", ".")) / "xone-native"
    parser.add_argument("--root", type=Path, default=default, help="console root (default: %(default)s)")
    args = parser.parse_args()
    prepare(args.image.resolve(strict=True), Path(args.root).resolve())


if __name__ == "__main__":
    main()
