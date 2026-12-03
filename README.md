# DPSQLStudio

A native Windows x64 Oracle SQL development and interactive data-analysis workspace by Dhiraj Kumar Pathak (TechnoPKG).

**Research software release candidate.** The Microsoft Store lists an original release date of 2026-09-29 and installed package version 1.0.2.0. This source snapshot is not yet verified to reproduce that exact binary.

## Features
- SQL editor, multiple tabs and connections, query execution and database object browsing.
- Local sheets, lookup, pivot, dataset comparison and hierarchy exploration.
- SQL/PL-SQL formatting, CSV/XLSX/JSON/XML/HTML export and charts.
- Oracle OCI connection with optional wallet configuration.

## Architecture
C++17, Win32, GDI+, Windows cryptography and Oracle OCI. The static MSVC runtime and delay-loaded OCI dependency reduce application-side deployment requirements. The Oracle client is separately installed. The browser-based 3D schema view references external Three.js resources; it is not fully offline.

## Build
Use Windows x64, Visual Studio with Desktop development with C++, CMake 3.21+, Ninja and the Oracle Instant Client x64 SDK. From an x64 developer command prompt:

```powershell
cmake --preset x64-Release -DOCI_SDK="C:/oracle/instantclient/sdk" -DOCI_LIB="C:/oracle/instantclient/sdk/lib/msvc"
cmake --build --preset x64-Release
```

Launch `out/build/x64-Release/DPSQLStudio.exe`. Configure your separately installed Instant Client folder and your own database connection. Build steps require Windows validation.

## Evaluation
Use a disposable Oracle schema only. The scripts in tests/ may drop tables and modify data. See docs/Data_Tools_Walkthrough.md for expected outputs. No benchmark performance or correctness results are claimed yet.

## Citation
See CITATION.cff. DOI pending. Historical documentation: https://technopkg.com/blog/dpsqlstudio-tour-editor-grid-sql-toolset

## Rights
Copyright 2026 Dhiraj Kumar Pathak. The DPSQLStudio source code is released under the MIT License; see [LICENSE](LICENSE). Oracle Instant Client is not bundled and remains subject to its own terms. External browser libraries remain subject to their respective licenses.
