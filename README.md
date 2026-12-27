# VideoPlayer

Qt6 + libmpv 기반 데스크탑 비디오 플레이어. 모던 다크/라이트 UI, 플레이리스트 + 평점/메모 메타데이터, 인덱스 시트 썸네일, NVIDIA Image Scaling(NIS) 업스케일링, Windows 기본 재생기 통합을 지원합니다.

## 설치 (Windows x64)

[Releases](https://github.com/ljhoo24/Neo_VideoPlayer/releases/latest)에서 받습니다.

- **설치파일** — `VideoPlayer-x.y.z-Setup.exe` 실행. Program Files 설치, 시작메뉴/바탕화면 바로가기, Visual C++ 런타임, **기본앱 후보 등록**, 제거 프로그램 포함.
- **포터블** — `VideoPlayer-x.y.z-portable-x64.zip` 압축 해제 후 `VideoPlayer.exe` 실행. 설치 불필요, 런타임 DLL 동봉.

### 기본 재생기로 설정
설치 후 **설정 → 앱 → 기본 앱**에서 `VideoPlayer` 검색 → 확장자 지정, 또는 영상 우클릭 → **연결 프로그램 → VideoPlayer**.
지원: `mp4 mkv avi mov wmv flv webm m4v ts m2ts mpg mpeg 3gp ogv`

## 독립 실행 앱 연동

각 앱을 따로 사용할 수 있습니다. 외부 앱 설치나 계정 연동 없이 VideoPlayer를 시작할 수 있습니다.

| 작업 | 시작 위치 |
|---|---|
| [파일 이동 후 복구와 중복 확인](docs/Library.md) | 재생목록 ⋯ → 파일 연결 관리 |
| [FaceSort 인물 검색·통계와 무작위 재생](docs/People.md) | 재생목록 ⋯ → FaceSort 또는 인물 필터 및 통계 |
| [Media File Manager 장면 시트와 ImageEditor 편집](docs/Sheets.md) | 도구 → 장면 시트 또는 현재 프레임 |
| [WinOverlay 타이머와 브라우저 재생 제어](docs/PlaybackLinks.md) | 도구 → 외부 앱 연동 |

## 주요 기능

### 재생
- 시작 화면에서 **파일 열기** 또는 Ctrl+O로 첫 영상을 즉시 재생합니다. 기존 재생을 유지하려면 재생목록의 **+** 또는 **파일 → 재생목록에 파일 추가**를 사용합니다.
- 재생 바에서 음량, 배속, 반복, 미니 플레이어, 전체화면을 조절합니다. 창이 좁으면 배속과 반복은 **재생 도구(⋯)**에서 바꿀 수 있습니다.
- **보기 → 제목에 영상 정보 표시**로 제목과 함께 해상도·코덱·FPS를 표시합니다. 음량·배속·탐색·반복 변경과 재생 오류는 영상 위에 표시됩니다.
- libmpv 임베드 (`vo=gpu`, `hwdec=auto-safe`). 자연 종료 시 자동 다음 곡, 1편/전체 반복.
- **재생 속도** 0.5×–2.0×, **A-B 구간 반복**, **프레임 단위 이동**(앞/뒤).
- **이어보기**: 영상별 마지막 위치 기억 후 재생 시 이어서 (옵션에서 on/off, 끝까지 본 영상은 처음부터).
- **볼륨**: 음소거 상태와 마지막 음량을 따로 기억하고, Up/Down 키로 ±5, 음소거 토글.

### 플레이리스트 / 라이브러리
- SQLite 백엔드. 검색 텍스트 / 최소 평점 필터, 드래그 앤 드롭, 폴더 재귀 스캔.
- 파일과 폴더는 백그라운드에서 등록합니다. 진행 창에서 취소하면 이미 저장된 묶음은 유지됩니다. 네트워크 드라이브에서는 현재 파일 조회가 끝난 뒤 취소될 수 있습니다.
- 여러 파일을 드롭하면 중복 없이 입력 순서대로 맨 위에 배치합니다. 영상 영역에 드롭하면 첫 파일을 재생합니다. 스캔 중 다른 영상을 열거나 정지하면 새 요청을 우선합니다.
- **목록 / 썸네일 그리드**를 재생목록 상단이나 옵션에서 전환합니다. 패널 너비에 따라 열 수가 조절됩니다. 상세 영역 위의 구분선을 끌어 높이를 조절합니다.
- Ctrl+F로 검색합니다. 검색창에서 Enter로 첫 항목에 이동하고 목록에서 Enter로 재생합니다. 검색과 최소 평점은 **필터 모두 해제**로 함께 지웁니다.
- 재생 항목에 **현재 재생 표시, 진행률과 평점**을 함께 표시.
- 재생 중 다른 항목을 선택해도 다음/이전·자동 다음은 **재생 중인 영상** 기준으로 동작.
- 선택 삭제와 전체 삭제 시 저장된 정보의 삭제 범위를 확인합니다. 마지막 삭제는 15초 동안 상태 표시줄의 **삭제 취소**로 복원할 수 있습니다. 같은 영상을 다시 등록한 경우 새 정보를 덮어쓰지 않습니다.
- 재생목록 제목 옆 **⋯ → 재생목록 전체 삭제** 메뉴으로 숨겨진 항목까지 한 번에 비우기. 원본 영상 파일은 유지되며, 등록 정보·평점·메모·북마크·이어보기 정보는 삭제.

### 메타데이터 / 썸네일
- 영상별 평점(0–100) + 자유 메모. 행 전환·종료 시 **자동 저장**. 저장 실패 시 재시도하거나 편집을 계속할 수 있습니다.
- **장면 시트**(좁은 패널에서는 **시트**) 메뉴에서 여러 영상의 4×3 시트를 찾거나 별도 디코더로 생성합니다. **장면 보기**에서 셀을 클릭해 이동하거나 우클릭으로 북마크와 대표 이미지를 지정합니다. 대표 이미지를 더블클릭하면 확대할 수 있습니다.
- **도구 → 현재 프레임**에서 PNG 저장, 클립보드 복사, ImageEditor 편집을 사용할 수 있습니다. 대표 이미지를 바꿔도 탐색 막대는 기존 시트를 사용합니다. [장면 시트와 캡처 사용법](docs/Sheets.md)
- 썸네일 목록은 필요할 때 이미지를 비동기로 읽고, 축소 이미지 캐시의 기본 한도는 32 MiB입니다.

### 화질 (업스케일)
- **끄기** — bilinear, 최대 속도
- **표준** — `ewa_lanczossharp` + sigmoid + deband + 가벼운 unsharp (모든 GPU)
- **NVIDIA NIS** — NIS GLSL 컴퓨트 셰이더 (RTX 권장). 옵션에서 샤프닝 강도 0.0–1.0 조절.

### UI / 시스템 통합
- **테마**: 다크 / 라이트 / **자동(시스템 추종, 실시간 전환)** + **강조 색 사용자 지정**. 벡터 아이콘 폰트(Material Icons) 임베드.
- 라이브러리 중심 레이아웃: 썸네일·메모·북마크는 접이식 상세 탭, 고급 재생 기능은 **재생 도구** 메뉴로 정리.
- **사이드 패널 접기/펴기**: 플레이어 옆 **화살표 띠**, **보기 → 사이드 패널 표시**, 또는 Ctrl+L로 재생목록 패널을 접어 플레이어를 넓게 사용. 패널 위치는 옵션에서 **왼쪽 / 오른쪽** 선택(즉시 반영).
- **마우스 제스처**: 영상 위 휠 = 볼륨, 더블클릭 = 전체화면 토글.
- **미니 플레이어**(Ctrl+M)는 화면 우하단에 열립니다. 창으로 복귀 버튼이나 Esc로 나옵니다. 볼륨은 휠과 방향키로 조절할 수 있습니다.
- **단일 인스턴스**: 실행 중 영상을 더블클릭하면 새 창 대신 기존 창에서 재생목록 맨 앞에 추가·재생.
- 옵션은 일반(재생·재생목록), 영상 및 화질, 오디오, 외관, 단축키 탭으로 구성됩니다. 업데이트로 추가된 기본 단축키가 저장된 키와 겹치면 기존 할당을 유지합니다. "단축키·테마 복원"으로 단축키·테마·강조 색 일괄 초기화.

### 상태 영속화
마지막 재생 항목, 검색/평점 필터, 업스케일 모드 + NIS 샤프닝, 볼륨, 테마/강조 색, 재생목록 보기, 사이드 패널 접힘/위치, 이어보기 설정, 윈도우 단축키 — 모두 `QSettings`로 재시작 시 복원.

## 기본 단축키

| 동작 | 키 | 동작 | 키 |
|---|---|---|---|
| 재생/일시정지 | Space | 5초 뒤로/앞으로 | ← / → |
| 볼륨 ±5 | ↑ / ↓ | 이전/다음 트랙 | Ctrl+← / Ctrl+→ |
| 프레임 뒤/앞 | , / . | 속도 −/+ | - / + |
| A 지점 / B 지점 / 해제 | [ / ] / \ | 반복 모드 | R |
| 전체화면 / 종료 | Enter / Esc | 썸네일 캡처 | F9 |
| 파일 열기 및 재생 | Ctrl+O | 옵션 | Ctrl+, |
| 사이드 패널 접기/펴기 | Ctrl+L | 재생목록 검색 | Ctrl+F |
| 미니 플레이어 | Ctrl+M | 폴더 추가 | Ctrl+Shift+O |

## 빌드

### 의존성
- **Qt 6.5+** (Widgets, Sql, **Network** 모듈)
- **libmpv** 2.x (Windows: shinchiro의 [mpv-dev-x86_64](https://sourceforge.net/projects/mpv-player-windows/files/libmpv/))
- **CMake 3.20+** 또는 Visual Studio 2022+

### CMake (권장)
Windows에서는 Visual Studio의 **x64 Native Tools Command Prompt**에서 실행합니다. Ninja는 PATH 또는 Visual Studio 개발 환경에서 찾습니다. Qt는 기본 설치 위치(`C:/Qt`)에서 호환되는 MSVC x64 키트를 찾습니다. 별도 설치 경로는 `QTDIR` 또는 `CMAKE_PREFIX_PATH`, `MPV_ROOT` 환경 변수나 로컬 `CMakeUserPresets.json`으로 지정할 수 있습니다.

```bash
# libmpv dev 패키지를 C:/tools/mpv-dev-x86_64에 압축 해제했다면:
cmake --preset windows-x64-release
cmake --build build/release
```
다른 위치면 `-DMPV_ROOT=<path>`. `windeployqt`가 Qt DLL을 자동 배포하고, `libmpv-2.dll` + `shaders/NVScaler.glsl`도 POST_BUILD에서 복사됩니다. `--compiler-runtime`으로 MSVC 런타임도 함께 배포.

### 자동화 테스트
```bash
powershell -ExecutionPolicy Bypass -File scripts/run-tests.ps1
```

스크립트가 Visual Studio의 CMake/MSVC 환경까지 자동으로 찾아 구성·빌드·CTest 실행을 진행합니다. 테스트는 임시 SQLite DB와 격리된 설정, Qt 오프스크린 플랫폼을 사용합니다. UI와 재생목록을 확인하고 합성한 YUV 영상으로 독립 디코더와 12장 미리보기를 검증합니다. 실제 사용자 DB나 영상 파일은 변경하지 않습니다. 테스트 타깃이 필요 없는 배포 전용 구성에서는 CMake 설정에 `-DBUILD_TESTING=OFF`를 추가할 수 있습니다.

### Visual Studio
`VideoPlayer.slnx` 열고 빌드. 또는 폴더를 열어 `CMakePresets.json`으로 빌드. `MpvRoot`/`Qt6*` 매크로는 `VideoPlayer/VideoPlayer.vcxproj` 상단에서 확인.

### 설치파일 (Inno Setup)
```powershell
ISCC.exe /DSrcDir="<build\release>" installer\VideoPlayer.iss
```

### 앱 아이콘

`icon.png`는 투명 배경의 원본이며, `icon.ico`는 탐색기·작업표시줄·앱 창·설치파일에서 공통으로 사용합니다. 원본 교체 후 Pillow가 설치된 Python으로 `python scripts/generate-icon.py`를 실행하면 16, 20, 24, 32, 40, 48, 64, 96, 128, 256px 크기가 포함된 ICO를 다시 만듭니다.

## 디렉터리 구조

```
VideoPlayer/
├── CMakeLists.txt               # 메인 빌드 스크립트
├── CMakePresets.json            # CMake 프리셋 (VS 폴더 빌드용)
├── VideoPlayer.slnx             # Visual Studio 솔루션
├── installer/VideoPlayer.iss    # Inno Setup 설치파일 스크립트
├── scripts/                     # 빌드/테스트 및 기본앱 등 PowerShell
├── icon.ico, icon.png           # 아이콘
├── reference/                   # 인덱스 시트 알고리즘 Python 레퍼런스
├── tests/                       # Qt Test 기반 DB/플레이리스트 자동화 테스트
└── VideoPlayer/
    ├── main.cpp                 # 엔트리포인트 + 테마 로드
    ├── SingleInstance.{h,cpp}   # 사용자별 실행 잠금과 파일 열기 IPC
    ├── MediaImportJob.{h,cpp}   # 백그라운드 폴더 탐색과 일괄 등록
    ├── MainWindowImport.cpp     # 가져오기 진행 표시와 취소
    ├── MainWindowThumbnails.cpp # 스크린샷, 이미지 가져오기, 시트 저장
    ├── IndexSheetGenerator.{h,cpp} # 별도 mpv 디코더로 12장 미리보기 생성
    ├── MainWindow.{h,cpp}       # 최상위 윈도우, UI, ImageViewerDialog
    ├── MpvPlayerWidget.{h,cpp}  # libmpv 임베드 + 업스케일/속도/프레임 + 제스처
    ├── PlaylistModel.{h,cpp}    # 필터/정렬 가능한 Qt 모델 + 그리드 썸네일
    ├── DatabaseManager.{h,cpp}  # SQLite I/O + 스키마 마이그레이션
    ├── OptionsDialog.{h,cpp}    # 단축키 + 일반/테마 옵션
    ├── IconFont.{h,cpp}         # Material Icons 폰트 로드 + 아이콘 렌더
    ├── ThemeManager.{h,cpp}     # 다크/라이트/자동 테마 + 강조 색
    ├── app.rc                   # 윈도우 아이콘 리소스
    ├── resources/               # theme.qss(템플릿) + Material Icons 폰트(qrc)
    └── shaders/NVScaler.glsl    # NVIDIA Image Scaling v1.0.2 (MIT)
```

## 사용자 데이터 저장 위치 (Windows)

- DB / 썸네일 캐시: `%APPDATA%/CustomMedia/VideoPlayer/`
- 설정: `QSettings` (`HKCU\Software\CustomMedia\VideoPlayer`)
- 로그: `%APPDATA%/CustomMedia/VideoPlayer/app.log`
- NIS 런타임 셰이더: `%APPDATA%/CustomMedia/VideoPlayer/shaders/NVScaler-runtime-XXX.glsl`

## 라이선스

본 저장소의 코드는 별도 명시 없는 한 비공개입니다. 외부 자산:

- `VideoPlayer/shaders/NVScaler.glsl` — NVIDIA Image Scaling v1.0.2 (MIT, © 2022 NVIDIA CORPORATION). agyild가 mpv용으로 포팅.
- `VideoPlayer/resources/fonts/MaterialIcons-Regular.ttf` — Material Icons (Apache License 2.0, © Google).
