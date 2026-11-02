# H-Tracer ESP32-C5 — Wi-Fi RSSI Collector

ESP32-C5 개발보드 4대(`N1`~`N4`)로 주변 Wi-Fi AP의 신호 세기(RSSI)를 수집하고, **Windows 노트북의 FastAPI 서버로 JSON 데이터를 전송**하는 ESP-IDF 펌웨어 프로젝트입니다.

> **프로젝트 범위**: 이 저장소는 ESP32-C5 **데이터 수집·전송 펌웨어**를 다룹니다. 칼만 필터, RSSI 기반 거리 환산, 좌표 추정, 그래프 및 CSV 저장은 서버/웹 대시보드에서 처리합니다. 본 코드는 Wi-Fi **FTM 거리 측정**을 구현하지 않습니다.

## 1. 시스템 구성

```text
ESP32-C5 N1 ─┐
ESP32-C5 N2 ─┤     Wi-Fi: HTRACER_HUB
ESP32-C5 N3 ─┼──→ 노트북 핫스팟 ──HTTP POST──→ FastAPI 서버
ESP32-C5 N4 ─┘                            /api/rssi (8000)
                                                │
                                                ├─ RSSI 필터링 및 데이터 저장
                                                └─ WebSocket /ws → 웹 대시보드
```

각 보드는 핫스팟에 **STA(Station) 모드**로 접속하며, 별도로 주변 AP를 스캔합니다. 노트북 자체 핫스팟(`HTRACER_HUB`)은 펌웨어에서 스캔 결과의 전송 대상에서 제외합니다.

## 2. 주요 기능

- 주변 Wi-Fi AP의 **SSID / BSSID / RSSI(dBm) / Channel** 수집
- ESP32-C5 4대의 `node_id`(`N1`~`N4`) 구분
- Active Scan 방식, 최대 `MAX_SCAN_APS`개 AP 레코드 조회(기본 20개)
- 수집 결과를 cJSON으로 직렬화하고 HTTP POST로 전송
- Wi-Fi 연결이 끊어졌을 때 자동 재연결 시도
- FastAPI 서버 응답의 `delay_ms`를 받아 다음 스캔 전 대기 시간에 반영

## 3. 개발 환경

| 구분 | 사용 환경 |
| --- | --- |
| 보드 | ESP32-C5 개발보드 × 4 |
| 개발 프레임워크 | **ESP-IDF 6.0.2** 기준 |
| 개발 도구 | VS Code + ESP-IDF Extension 또는 ESP-IDF 터미널 |
| 언어 | C |
| 네트워크 | 노트북 모바일 핫스팟 (`HTRACER_HUB`) |
| 데이터 형식 | JSON (HTTP POST) |
| 서버 | Python FastAPI (별도 실행) |

### 프로젝트 파일 구성

```text
h-tracer-esp32-c5/
├── CMakeLists.txt
├── main/
│   ├── main.c                 # Wi-Fi 연결, RSSI 스캔 및 HTTP 전송
│   ├── CMakeLists.txt         # ESP-IDF 컴포넌트 설정
│   └── idf_component.yml     # cJSON 의존성
├── sdkconfig.defaults         # 선택 사항: 재현 가능한 기본 설정
└── README.md
```

> 파일 이름이 `ftm_main.c` 등으로 다르다면 `main/CMakeLists.txt`의 `SRCS` 항목을 실제 파일명과 일치시켜야 합니다.

## 4. 설정

### 4-1. 보드별 설정 (`main/main.c`)

소스의 사용자 설정 구간에서 노드 이름과 네트워크 정보를 맞춥니다.

```c
#define MY_NODE_NAME       "N1"  // N1 / N2 / N3 / N4
#define LAPTOP_AP_SSID     "YOUR_HOTSPOT_SSID"
#define LAPTOP_AP_PASS     "YOUR_HOTSPOT_PASSWORD"
#define LAPTOP_SERVER_URL  "http://192.168.137.1:8000/api/rssi"
#define MAX_SCAN_APS       20
```

- **노드별로 `MY_NODE_NAME`만** `N1`, `N2`, `N3`, `N4`로 변경하여 각각 플래싱합니다.
- `192.168.137.1`은 Windows 모바일 핫스팟에서 흔히 쓰이는 주소입니다. **실제 노트북의 핫스팟 IP를 확인**한 뒤 설정하세요.
- 서버는 해당 네트워크 인터페이스에서 접근할 수 있도록 `0.0.0.0:8000`으로 실행하고, Windows 방화벽에서 필요한 포트 접근을 허용해야 합니다.
- 원본 코드에는 핫스팟 SSID `HTRACER_HUB`를 제외하는 조건이 있습니다. SSID를 변경했다면 제외 조건도 함께 확인하세요.

> ⚠️ **공개 GitHub 저장소에 실제 Wi-Fi 비밀번호를 올리지 마세요.** 현재 펌웨어는 비밀번호를 C 소스에 직접 입력하는 구조이므로 **커밋 전에 반드시 예시 문자열로 교체**하거나 로컬 비공개 설정 방식으로 분리해야 합니다. 이미 커밋했다면 비밀번호를 변경하고 Git 기록에서도 노출을 처리하세요. `.gitignore`는 이미 추적 중인 소스의 비밀번호를 숨겨 주지 않습니다.

### 4-2. cJSON 의존성 (ESP-IDF 6.x)

ESP-IDF 6.x에서는 cJSON을 별도 컴포넌트로 추가합니다. `main/idf_component.yml`:

```yaml
dependencies:
  espressif/cjson: "^1.7.19"
```

`main/CMakeLists.txt` 예시:

```cmake
idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_client
)
```

> ESP-IDF 6.x에서는 이전의 내장 `json` 컴포넌트를 `REQUIRES`에 넣지 않습니다.

### 4-3. 앱 파티션 크기

프로그램 크기가 기본 **1 MiB** 앱 파티션을 초과하면 빌드 마지막에 `app partition is too small` 오류가 발생할 수 있습니다.

```bash
idf.py menuconfig
```

`Partition Table`에서 **Single factory app (large), no OTA (1.5MB)**를 선택한 뒤 저장합니다. 이 구성은 **OTA 업데이트를 지원하지 않습니다.** 보드의 플래시 용량과 다른 파티션 설정이 적절한지도 확인하세요.

## 5. 빌드 및 업로드

프로젝트 루트에서 ESP-IDF 환경을 활성화한 후 실행합니다.

```bash
# 타깃 선택 (프로젝트별 최초 1회 또는 타깃 변경 시)
idf.py set-target esp32c5

# 의존성/설정 갱신 후 빌드
idf.py reconfigure
idf.py build

# 보드를 USB로 연결한 뒤 업로드 및 로그 보기
idf.py -p <PORT> flash monitor
```

- Windows 포트 예시: `COM5`
- macOS 포트 예시: `/dev/cu.usbmodemXXXX`
- 모니터 종료: `Ctrl + ]`

**N1~N4 각각** `MY_NODE_NAME`을 바꾸어 빌드·업로드하세요. 성공적으로 업로드한 프로그램은 전원을 다시 공급하면 자동 실행됩니다.

## 6. 서버 연동 JSON 규격

### ESP32-C5 → FastAPI

- Method: `POST`
- Endpoint: `http://<SERVER_IP>:8000/api/rssi`
- Header: `Content-Type: application/json`

예시 요청:

```json
{
  "node_id": "N1",
  "aps": [
    {
      "ssid": "Example_AP",
      "bssid": "AA:BB:CC:DD:EE:FF",
      "rssi": -58,
      "channel": 6
    },
    {
      "ssid": "Office_WiFi",
      "bssid": "11:22:33:44:55:66",
      "rssi": -70,
      "channel": 44
    }
  ]
}
```

| 필드 | 자료형 | 설명 |
| --- | --- | --- |
| `node_id` | string | ESP32-C5 보드 식별자 (`N1`~`N4`) |
| `aps` | array | 스캔된 AP 목록 |
| `ssid` | string | Wi-Fi 네트워크 이름 |
| `bssid` | string | AP의 MAC 주소 |
| `rssi` | number | 수신 신호 세기 (dBm) |
| `channel` | integer | Wi-Fi 채널 |

### FastAPI → ESP32-C5

서버 응답 예시:

```json
{
  "status": "ok",
  "delay_ms": 500
}
```

펌웨어는 응답에 포함된 `delay_ms`가 50 이상인 경우 다음 루프의 **대기 시간**으로 사용합니다. 이는 스캔과 HTTP 요청에 걸리는 시간을 제외한 지연 값이므로, **실제 데이터 측정 간격이 정확히 500ms로 고정되는 것은 아닙니다.**

## 7. 실행 확인

ESP-IDF Monitor에 다음과 유사한 메시지가 출력되면 연결·전송을 확인할 수 있습니다.

```text
I HTRACER_NODE: === H-Tracer [N1] 시작 (노트북 직결 모드) ===
I HTRACER_NODE: [N1] 노트북 연결 완료! 할당받은 IP: 192.168.137.x
I HTRACER_NODE: [N1 -> 노트북] 핫스팟 5개 전송 완료 (주기: 500 ms)
```

실제 IP, AP 개수, 로그 문구는 환경과 빌드에 따라 달라질 수 있습니다. FastAPI 터미널에서도 `POST /api/rssi ... 200 OK`를 확인하세요.

## 8. 문제 해결

| 증상 | 확인할 사항 |
| --- | --- |
| `cJSON.h`를 찾을 수 없음 | `main/idf_component.yml` 설정, `idf.py reconfigure` 및 재빌드 |
| 앱 파티션 용량 초과 | 1.5MB 앱 파티션 선택 또는 파티션 구조 조정 |
| Wi-Fi 연결 실패 | SSID/비밀번호, 노트북 핫스팟 활성화 및 지원 대역 확인 |
| HTTP 전송 실패 | 서버 IP, 포트 8000, FastAPI 실행 여부, 방화벽 |
| HTTP 200인데 웹 화면이 비어 있음 | 서버의 `/ws` WebSocket과 HTML 연동 확인(펌웨어와 별도 문제) |
| 핫스팟 `HTRACER_HUB`가 보이지 않음 | 펌웨어에서 해당 SSID를 전송 제외하도록 설정한 상태 |
| 화면 RSSI가 계속 같은 값임 | 서버가 마지막 측정값을 반복 전송하는지 확인; 실제 스캔 간격과 구분 필요 |

## 9. 현재 구현의 한계 및 개선 방향

- **RSSI ≠ 정확한 거리**: 신호 세기는 장애물, 다중경로, 기기 방향 및 간섭에 따라 변동합니다. 서버에서 거리를 계산할 경우 현장 보정이 필요합니다.
- **수집 주기 ≠ 정확한 시간 동기화**: 4대의 보드는 독립적으로 스캔하므로, 같은 시간에 측정했다고 보장할 수 없습니다.
- **관측 AP 수 제한**: 현재 코드는 최대 20개 레코드만 가져옵니다. 검색 결과 순서와 제외 규칙에 따라 실제 전송 AP 수는 더 적을 수 있습니다.
- **핫스팟 자체 제외**: `HTRACER_HUB`가 ESP32에서 제외되면 서버의 제외 목록에서 해제해도 나타나지 않습니다. 해당 신호를 보려면 펌웨어 수정이 필요합니다.
- **HTTP/설정 보안**: 현재 설계는 암호화되지 않은 HTTP와 소스 내 Wi-Fi 인증정보를 사용하므로 신뢰할 수 있는 실험용 네트워크에서만 사용하도록 합니다.
- **향후 개선**: 스캔 완료 시각·시퀀스 번호 추가, BSSID 기반 선택적 제외, 연결 상태 모니터링, 설정 정보의 안전한 분리 등을 고려할 수 있습니다.

## 10. GitHub 게시 전 확인

1. `main/main.c`의 **실제 핫스팟 비밀번호**를 공개하지 않도록 점검합니다. 공개 저장소에는 예시 값만 넣거나, 인증정보를 추적되지 않는 로컬 설정 파일로 분리합니다.
2. `build/`, 임시 로그 등 생성물을 Git에 포함하지 않습니다. 기본 ESP-IDF `.gitignore`를 확인하세요.
3. `sdkconfig`를 저장소에서 제외한다면, 재현에 필요한 타깃/파티션 설정은 `sdkconfig.defaults` 등으로 별도 관리하세요.
4. 프로젝트 루트에 이 `README.md`를 두면 GitHub 저장소 메인 화면에 자동 표시됩니다.

기본 `.gitignore`에 누락된 항목이 있다면 다음 예시를 참고할 수 있습니다.

```gitignore
build/
sdkconfig.old
*.log
```

> 이미 Git이 추적 중인 파일은 `.gitignore`에 추가해도 자동으로 제거되지 않습니다. 게시 전에 `git status`와 커밋 변경 내용을 확인하세요.

## 참고 문서

- [Espressif ESP-IDF Programming Guide](https://docs.espressif.com/projects/esp-idf/en/v6.0.2/)
- [ESP-IDF 6.0 JSON 컴포넌트 변경 안내](https://docs.espressif.com/projects/esp-idf/en/v6.0/esp32/migration-guides/release-6.x/6.0/protocols.html)
- [ESP-IDF Partition Tables](https://docs.espressif.com/projects/esp-idf/en/v6.0.2/esp32/api-guides/partition-tables.html)

---

**H-Tracer** — ESP32-C5 기반 Wi-Fi RSSI 수집 시스템 (펌웨어 파트)
