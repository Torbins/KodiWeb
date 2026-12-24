#!/usr/bin/env python3
"""Add the KodiWeb fonts folder to Chromium's Windows font collection."""
import pathlib
import sys

path = pathlib.Path(sys.argv[1]) / "ui/gfx/win/direct_write.cc"
source = path.read_text(encoding="utf-8")
if "KODIWEB_FONTS_DIR" in source:
    sys.exit(0)


def replace(old, new):
    global source
    if source.count(old) != 1:
        sys.exit(f"Font patch anchor not unique: {old}")
    source = source.replace(old, new)


replace(
    '#include "ui/gfx/win/direct_write.h"\n',
    '''#include "ui/gfx/win/direct_write.h"

#include <windows.h>
#include <cstdlib>

''',
)
replace(
    "void SetDirectWriteFactory(IDWriteFactory* factory) {",
    """bool GetKodiWebFontCollection(IDWriteFactory* base_factory,
                              IDWriteFontCollection** collection) {
  const wchar_t* directory = _wgetenv(L"KODIWEB_FONTS_DIR");
  if (!directory || !*directory) {
    return false;
  }

  // The browser's font service opens these files for sandboxed renderers
  // just as it does for fonts installed outside the system Fonts directory.
  using Microsoft::WRL::ComPtr;
  ComPtr<IDWriteFactory5> factory;
  ComPtr<IDWriteFontSetBuilder1> builder;
  ComPtr<IDWriteFontSet> system;
  if (FAILED(base_factory->QueryInterface(IID_PPV_ARGS(&factory))) ||
      FAILED(factory->CreateFontSetBuilder(&builder)) ||
      FAILED(factory->GetSystemFontSet(&system))) {
    return false;
  }

  const std::wstring prefix = std::wstring(directory) + L"\\\\";
  WIN32_FIND_DATAW entry{};
  HANDLE files = FindFirstFileW((prefix + L"*").c_str(), &entry);
  if (files == INVALID_HANDLE_VALUE) {
    return false;
  }
  bool added = false;
  do {
    if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      continue;
    }
    const std::wstring name(entry.cFileName);
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) {
      continue;
    }
    const wchar_t* ext = name.c_str() + dot;
    if (_wcsicmp(ext, L".ttf") && _wcsicmp(ext, L".otf") &&
        _wcsicmp(ext, L".ttc")) {
      continue;
    }
    ComPtr<IDWriteFontFile> font;
    if (SUCCEEDED(factory->CreateFontFileReference(
            (prefix + name).c_str(), nullptr, &font)) &&
        SUCCEEDED(builder->AddFontFile(font.Get()))) {
      added = true;
    }
  } while (FindNextFileW(files, &entry));
  FindClose(files);

  ComPtr<IDWriteFontSet> fonts;
  ComPtr<IDWriteFontCollection1> combined;
  if (!added || FAILED(builder->AddFontSet(system.Get())) ||
      FAILED(builder->CreateFontSet(&fonts)) ||
      FAILED(factory->CreateFontCollectionFromFontSet(fonts.Get(), &combined))) {
    return false;
  }
  return SUCCEEDED(combined.CopyTo(collection));
}

void SetDirectWriteFactory(IDWriteFactory* factory) {""",
)
replace(
    "  sk_sp<SkFontMgr> direct_write_font_mgr = SkFontMgr_New_DirectWrite(",
    """  if (!should_use_collection) {
    should_use_collection = GetKodiWebFontCollection(factory.Get(), &collection);
  }
  sk_sp<SkFontMgr> direct_write_font_mgr = SkFontMgr_New_DirectWrite(""",
)
path.write_text(source, encoding="utf-8")
