# OTA 관리 시스템

Over-The-Air (OTA) 업데이트 시스템 - 임베디드 디바이스용 웹 기반 업데이트 관리 도구

## 주요 기능

- **파일 업로드**: Model (.mxq), App (.tar.gz), Code (.tar.gz) 파일 업로드
- **원격 배포**: MQTT를 통한 실시간 업데이트 배포
- **디바이스 모니터링**: 연결된 디바이스 상태 실시간 확인
- **로그 관리**: 디바이스별 업데이트 로그 수집 및 조회
- **SHA256 검증**: 파일 무결성 자동 검증

## 시스템 구성

### 서버 (ota_web.py)
- **웹 인터페이스**: Flask 기반 (포트 1992)
- **MQTT 브로커**: Mosquitto (포트 1883)
- **파일 저장소**: 로컬 uploads 디렉토리

### 클라이언트 (ota_client.cpp)
- **MQTT 연결**: 포트 3333으로 서버 연결
- **파일 다운로드**: wget을 통한 HTTP 다운로드
- **자동 설치**: tar.gz 압축 해제 및 심볼릭 링크 관리

## 설치 방법

### 서버 설정

1. 필수 패키지 설치:
```bash
pip install -r requirements.txt
```

2. Mosquitto MQTT 브로커 설치 및 실행:
```bash
# Ubuntu/Debian
sudo apt-get install mosquitto mosquitto-clients

# 포트 설정 (1883, 3333)
sudo systemctl start mosquitto
```

3. 서버 실행:
```bash
python ota_web.py
```

웹 UI: http://localhost:1992

### 클라이언트 빌드

```bash
# 필수 라이브러리 설치
apt-get install libpaho-mqtt-dev libfastjson-dev

# 컴파일
g++ -o ota_client ota_client.cpp -lpaho-mqtt3c -lfastjson -lpthread -std=c++11

# 실행
./ota_client
```

## 사용법

### 1. 파일 업로드
1. 웹 UI에서 "파일 업로드" 섹션으로 이동
2. 파일 선택 (model: .mxq, app/code: .tar.gz)
3. 종류 선택 (model/app/code)
4. 버전 입력 (예: 1.0.1)
5. 업로드 버튼 클릭

### 2. 업데이트 배포
1. "배포 명령" 섹션에서 업데이트 타입 선택
2. 업로드한 파일명 입력
3. 버전 입력
4. 대상 디바이스 ID 입력 (비우면 전체 배포)
5. "배포 실행" 버튼 클릭

### 3. 디바이스 모니터링
- "연결된 디바이스" 섹션에서 실시간 상태 확인
- 각 디바이스의 App, Model, Code 버전 확인
- 최종 연결 시간 확인

## API 엔드포인트

### 파일 관리
- `GET /api/files` - 업로드된 파일 목록 조회
- `POST /api/upload` - 파일 업로드
- `GET /download/<filename>` - 파일 다운로드

### 디바이스 관리
- `GET /api/devices` - 연결된 디바이스 목록 조회
- `GET /api/logs?device_id=<id>` - 디바이스 로그 조회

### 배포
- `POST /api/deploy` - 업데이트 배포
  ```json
  {
    "type": "update_model | update_app | update_code",
    "filename": "example.mxq",
    "version": "1.0.1",
    "device_id": "optional"
  }
  ```

## 설정

### 서버 설정 (ota_web.py)
```python
WEB_PORT = 1992              # 웹 포트
MQTT_HOST = "127.0.0.1"      # MQTT 브로커 주소
MQTT_PORT = 1883             # MQTT 브로커 포트
PUBLIC_BASE_URL = "http://121.148.45.56:1992"  # 공개 다운로드 URL
```

### 클라이언트 설정 (/mnt/sdcard/ota/ota_config.json)
```json
{
  "mqtt": {
    "host": "121.148.45.56",
    "port": 3333,
    "status_interval_sec": 5
  },
  "http": {
    "base_url": "http://121.148.45.56:1992"
  },
  "app": {
    "name": "SleepMon",
    "version": "1.0.0"
  },
  "model": {
    "name": "model_v1.mxq",
    "version": "1.0.0"
  }
}
```

## 디렉토리 구조

```
.
├── ota_web.py              # Flask 웹 서버
├── ota_client.cpp          # C++ 클라이언트
├── templates/
│   └── index.html          # 웹 UI 템플릿
├── uploads/                # 업로드된 파일 저장소
├── uploads_meta.json       # 파일 메타데이터
└── requirements.txt        # Python 패키지 목록
```

## 주의사항

1. **파일 형식**:
   - Model: .mxq 파일만
   - App/Code: .tar.gz 압축 파일만

2. **SHA256 검증**:
   - 모든 파일은 자동으로 SHA256 해시가 생성됨
   - 클라이언트에서 다운로드 후 자동 검증

3. **버전 관리**:
   - App/Code는 버전별 디렉토리로 관리
   - 심볼릭 링크로 현재 버전 지정

4. **네트워크**:
   - 서버는 공인 IP에서 1992(HTTP), 3333(MQTT) 포트 개방 필요
   - 클라이언트는 3333 포트로 MQTT 연결

## 트러블슈팅

### 디바이스가 연결되지 않는 경우
- MQTT 브로커 상태 확인: `sudo systemctl status mosquitto`
- 포트 개방 확인: `netstat -tlnp | grep 3333`
- 클라이언트 로그 확인

### 파일 업로드가 실패하는 경우
- 파일 형식 확인 (.mxq, .tar.gz)
- uploads 디렉토리 권한 확인
- 디스크 공간 확인

### 배포가 동작하지 않는 경우
- 업로드된 파일 목록에서 파일명 확인
- 디바이스 연결 상태 확인
- MQTT 브로커 로그 확인

## 라이선스

MIT License
