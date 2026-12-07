# BridgePlay-ForDualSense

**[English](README.md)** | **한국어 (Korean)**

macOS(**Bridgeplay / CrossOver / Wine**) 환경에서 Windows 게임을 실행할 때 **Sony DualSense (`054C:0CE6`)** 및 **DualSense Edge (`054C:0DF2`)**의 **유선(USB-C)** 및 **무선(블루투스)** 기능을 완벽하게 지원하는 통합 런타임입니다.

**커널 확장(kext) 없이, 블루투스 L2CAP 입력 끊김 없이** Apple Silicon Mac에서 PlayStation PC SDK(`libScePad`) 포팅 게임 및 일반 Raw HID / WASAPI / SDL 게임의 **100% 3 kHz 보이스코일 HD 햅틱**, **컨트롤러 내장 스피커**, **적응형 트리거**, **무중단 USB ↔ 블루투스 핫스왑**을 모두 구현합니다.

---

## 지원 기능 비교

| 기능 | 유선 (USB-C) | 무선 (블루투스) |
| --- | --- | --- |
| **3 kHz 보이스코일 HD 햅틱** | 100% 순정 4채널 48 kHz 직결 | **100% 풀 3 kHz 스테레오 (`0xD2` 2×64B)** |
| **컨트롤러 내장 스피커** | 100% 순정 4채널 48 kHz 직결 | **100% 동시 출력 (`0x33` 24 kbps Hybrid Fullband Mono) / 단독 시 `0x32` 48 kbps** |
| **적응형 트리거 (L2 / R2)** | 100% (`1000 Hz` USB `0x02`) | **100% (`0x31` 이벤트 즉시 전송 + 중복 억제)** |
| **유선 ↔ 무선 핫스왑** | 게임 재시작 없이 실시간 전환 | 게임 재시작 없이 실시간 전환 |
| **3.5mm 이어폰 잭 & 배터리** | 자동 감지 | 자동 감지 (Feature Report `0x05` 언락) |
| **Mac / 에어팟 스피커 분리 출력** | — | 선택 가능 (`auto` / `mac_audio` 모드 + macOS 기본 출력 변경 실시간 반영) |

---

## macOS 블루투스에서 스피커 + 100% HD 햅틱 동시 구현 원리

macOS의 `IOBluetoothHIDDriver`는 액티브 모드 기준 블루투스 HID 출력 대역폭이 **초당 약 `10~11 KB/s`**로 제한되어 있어 PS5 순정 `0x39`(547B, `25.6 KB/s`) 리포트를 그대로 보낼 수 없으며, `IOBluetooth` L2CAP `PSM 0x0013`을 강제로 열면 macOS 기본 HID 입력 채널이 끊어집니다.

BridgePlay-ForDualSense v1.0.1은 인게임 실측 벤치마크(`bpds probe-active` · `bpds probe-opus`)를 통해 macOS 순정 `IOHIDDeviceSetReport` 안에서 이 물리 한계를 돌파했습니다:

| BT 리포트 포맷 (인게임 액티브 실측) | 페이로드 구성 | 실측 전송률 | 실측 대역폭 | 평균 지연 |
| --- | --- | --- | --- | --- |
| `0x32` (142B Sync @ 46.9 Hz) | 스피커 단독 (`48k`) 또는 햅틱 단독 (`100%`) | `46.8 / 46.9 Hz` | `6.49 KB/s` | `0.47 ms` |
| **`0x33` (206B Sync @ 46.9 Hz)** | **`100% 0xD2 (2×64B)` + `100% 0xD3 (2×30B)`** | **`46.5 / 46.9 Hz`** | **`9.36 KB/s`** | **`1.30~3.09 ms`** |
| `0x34` (270B Sync @ 46.9 Hz) | `100% 0xD2` + `48k 0xD3` | `34.5 / 46.9 Hz` | `9.09 KB/s` *(한계)* | `23.24 ms` |
| `0x39` (547B Sync @ 46.9 Hz) | PS5 순정 `160k` + `0xD2` | `18.6 / 46.9 Hz` | `9.95 KB/s` *(한계)* | `46.47 ms` |

실기 하드웨어로 검증된 핵심 기술:
- **`0x33` (206B) 0바이트 낭비 정밀 패킹**: `헤더(2B) + 0x91(8B) + 0xD2 햅틱(130B) + 0xD3 스피커(62B) + CRC32(4B) = 정확히 206B` (`9.66 KB/s`)로 macOS `~10 KB/s` 상한선 안쪽에 정확히 안착합니다.
- **듀얼센스 펌웨어 표준 Opus Hybrid Fullband (`TOC=0x70/0xF0`, Hard CBR `VBR=0`)**: 듀얼센스 펌웨어 내부에 표준 `libopus` 디코더가 살아 있음을 실기 검증했습니다. **Opus Hybrid Fullband 10 ms Mono**로 `0~8 kHz`는 SILK(부드러운 저·중역), `8~20 kHz`는 CELT(선명한 고역/효과음)가 분담하며, **Hard CBR(`VBR=0`)**로 전 프레임을 정확히 `30B/60B`로 채워(`short=0`, `c=0`) CELT 역방향 tail 패딩 오염("토통톹" 잡음)과 Code-3(`c=3`) 틱음을 모두 제거했습니다.
- **무드롭 미세 추격 페이싱**: 4-tap Catmull-Rom 3차 리샘플러(`48 kHz → 45 kHz`) + `0.92` 무편집 선형 리미터 + `106.7 ms` 링 상한 및 `64 ms` 초과 시 티 나지 않는 `19.5 ms` 추격 페이싱 + 혼잡 시 `450 ms` `0x32` 자동 완화 가드를 통해 **5,450+ 인게임 연속 패킷에서 `spkDrops=0`, `spkUnder=0`, `avg=1.295 ms`**를 달성했습니다.
- **범용 Win64 프록시 아키텍처**: `version.dll`/`dinput8.dll` 모드 로더와 충돌하지 않는 `hid.dll` + `mmdevapi.dll` + `bpds_core.dll` 구조이며, Wine COM `CoCreateInstance(Ex)` IAT 후킹 및 `libScePad.dll` 6개 핵심 함수 x86_64 인라인 디투어를 지원합니다.

---

## 사전 준비물

- **Apple Silicon Mac (macOS)** + CrossOver / Bridgeplay / Wine 환경
- **Xcode Command Line Tools** 및 **Homebrew** 패키지:

```bash
xcode-select --install
brew install opus pkg-config mingw-w64
```

---

## 빠른 설치 및 실행

### 1. 빌드
```bash
git clone https://github.com/Morkan1210/BridgePlay-ForDualSense.git
cd BridgePlay-ForDualSense
./build.sh
```

### 2. macOS 백그라운드 데몬 설치 및 실행
```bash
./build/macos/bpds install-daemon
~/bin/bpds status
```
*(CLI 심볼릭 링크를 `~/bin/bpds`에 생성하고 `com.bridgeplay.dualsense` LaunchAgent를 등록·시작합니다.)*

### 3. 게임에 설치
- **Bridgeplay / Steam AppID 기준**:
  ```bash
  bpds install <steam-appid>
  # 또는 게임 실행 파일(.exe)이 있는 폴더 경로 지정:
  bpds install "/path/to/Game"
  ```
- **CrossOver / Whisky / Heroic / 일반 Wine 사용자**:
  1. `bpds install "/path/to/Game"` 실행 (게임 `.exe` 옆에 `bpds_core.dll`, `hid.dll`, `mmdevapi.dll` 복사, 기존 파일은 `*.bpds.bak`으로 자동 백업)
  2. 보틀/런처 환경 변수에 Wine DLL 오버라이드 추가:
     ```text
     WINEDLLOVERRIDES="hid=n,b;mmdevapi=n,b"
     ```

---

## 주요 설정 및 CLI 명령어

설정은 `~/.config/bridgeplay-dualsense/config.json`에 저장되며 게임 재시작 없이 실시간 반영됩니다:

```bash
bpds status                                 # 연결 상태, USB/BT, 배터리, 이어폰 잭, 실시간 지연 확인
bpds config                                 # 현재 설정 조회
bpds config speaker_preamp 4                # 듀얼센스 스피커 프리앰프 (0..7, 기본값: 4)
bpds config bt_speaker_mode bt_experimental # 기본값: 0x33 100% HD 햅틱 + 본체 스피커 동시 출력
bpds config bt_speaker_mode auto            # 대안: 무선 시 컨트롤러 스피커를 Mac/에어팟으로 깔끔 분리
bpds config speaker_output_device "AirPods" # auto/mac_audio 모드 출력 장치 지정 (기본: "default")
bpds config usb_audio_mode direct           # 유선 0-hop 4채널 직결 ("direct" 또는 "daemon")
bpds audio-devices                          # macOS CoreAudio 출력 장치 목록 조회
bpds probe-active                           # 인게임 액티브 모드 0x32/33/34/36/39 대역폭 벤치마크
bpds probe-opus                             # 0x32 무병목 24 kbps Opus 코덱 청음 프로브
bpds test-speaker / test-haptics / test-triggers
bpds log on [--cat all|usb,bt,audio,hid,triggers,wasapi,scepad,ipc]
bpds log off                                # 상세 일별 로깅 토글 (기본값: OFF)
```

---

## 깔끔한 제거 (언인스톨)

```bash
bpds uninstall "/path/to/Game"   # 프록시 DLL 제거 및 *.bpds.bak 원본 자동 복구
bpds uninstall-daemon            # com.bridgeplay.dualsense LaunchAgent 중지·삭제 및 CLI 링크 제거
```

---

## 주의사항 및 면책 조항

- **싱글플레이 / 오프라인 게임 전용**: 게임 폴더에 프록시 DLL(`hid.dll`, `mmdevapi.dll`)을 배치하는 방식이므로, **안티치트(EAC, BattlEye, Vanguard, Ricochet 등)가 탑재된 온라인 멀티플레이 게임에는 절대 설치하지 마세요.**
- **블루투스 액티브 모드**: 컨트롤러를 책상에 두고 조작하지 않으면 macOS가 자동으로 절전(Sniff Mode, `~35 Hz`)으로 전환합니다. 인게임에서 조작을 시작하면 즉시 액티브 모드(`46.875 Hz`)로 올라오며, 에어팟 등 블루투스 이어폰과 동시에 사용할 때는 무선 대역폭 공유로 혼잡 완화 가드(`0x32`)가 간헐적으로 개입할 수 있습니다(에어팟 사용 시 `bpds config bt_speaker_mode auto`로 전환하면 컨트롤러 소리까지 에어팟으로 깔끔하게 합쳐서 들을 수 있습니다).
- **클린룸 오픈소스**: Sony 펌웨어, SDK 바이너리, 게임 에셋을 일절 포함하지 않습니다. **Sony Interactive Entertainment, Apple, CodeWeavers, Bridgeplay와 무관한 비공식 커뮤니티 오픈소스 프로젝트**입니다. DualSense는 Sony Interactive Entertainment Inc.의 등록 상표입니다.

## 감사 및 프로토콜 참고 자료 (Acknowledgments & Protocol References)

DualSense USB/블루투스 HID 리포트 규격을 공개 분석·문서화해 준 오픈소스 커뮤니티 프로젝트들에 깊이 감사드립니다:

- [awalol/DS5Dongle](https://github.com/awalol/DS5Dongle) & [loteran/DS5Dongle](https://github.com/loteran/DS5Dongle) — DualSense 블루투스 오디오·햅틱 리포트 구조 문서화
- [XephyLon/dualsense-bt-haptics](https://github.com/XephyLon/dualsense-bt-haptics) — 블루투스 오디오 프로토콜 연구 (`0x32`/`0x33`/`0x34` 리포트 패밀리)
- [yyusvf/ds5-bt-haptics](https://github.com/yyusvf/ds5-bt-haptics) — 블루투스 3 kHz 햅틱 및 제어 TLV 문서화
- [GeorgLegato/LinuxAudio4Dualsense5](https://github.com/GeorgLegato/LinuxAudio4Dualsense5) — DualSense 오디오 라우팅 및 프리앰프 비트 문서화
- [boykopovar/AnyPS5](https://github.com/boykopovar/AnyPS5) — DualSense HID 리포트 분석

*위 프로젝트들의 소스 코드는 단 한 줄도 복사하지 않았습니다. BridgePlay-ForDualSense는 하드웨어 상호운용성을 위해 공개 문서화된 DualSense HID 리포트 레이아웃과 상수 규격만 참조하여 처음부터 독립 작성한 클린룸 구현체입니다.*

## 라이선스

[MIT License](LICENSE)
