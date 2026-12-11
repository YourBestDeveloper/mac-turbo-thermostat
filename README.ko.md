# mac-turbo-thermostat

[English](README.md) | **한국어**

Intel Mac에서 **부팅할 때 Intel Turbo Boost를 끄고**, 그 뒤로는 **CPU 온도·팬 속도·CPU 전력에 따라 Turbo를 자동으로 켜고 끄는** LaunchDaemon입니다.
root로 실행되므로 로그인하거나 관리자 암호를 입력할 필요가 없습니다.

- 부팅 직후 Turbo OFF
- 잦은 전환 방지: 끄는 온도와 켜는 온도를 20°C 띄우고(히스테리시스), 조건이 일정 시간 지속될 때만 전환하며, 전환 후에는 최소 유지 시간과 backoff 적용
- 잠자기에서 깨어난 뒤에도 의도한 상태 유지
- 실제 하드웨어 상태를 CPUID로 확인
- kext 없이 쓰려면 `mode = lpm`: macOS 저전력 모드로 CPU를 제한 ([저전력 모드](#저전력-모드-mode--lpm) 참고)
- 메뉴 막대 아이콘으로 Turbo 상태와 그 이유를 표시 ([메뉴 막대 아이콘](#메뉴-막대-아이콘) 참고)

## 동작 원리

Turbo Boost는 `IA32_MISC_ENABLE`(MSR `0x1A0`)의 38번 비트를 설정하면 꺼집니다. macOS에서는 사용자 공간에서 MSR에 쓸 수 없으므로
[DisableTurboBoost.kext](https://github.com/nanoant/DisableTurboBoost.kext)(Adam Strzelecki, MIT)를 사용합니다.

| kext | 동작 | Turbo Boost |
|---|---|---|
| 로드 | 모든 CPU의 38번 비트를 설정 | **OFF** |
| 언로드 | 38번 비트를 해제 | ON |

데몬(`mac-turbo-thermostatd`)은 다음과 같이 동작합니다.

1. **부팅 시** kext를 로드합니다. `kernelmanagerd`가 준비될 때까지 재시도하고, 그래도 실패하면 30초마다 계속 시도합니다.
2. **`mode = auto`이면** 2초마다 SMC에서 온도·팬 속도·전력을 읽고, [자동 제어](#자동-제어) 규칙에 따라 kext를 로드하거나 언로드합니다.
   **`mode = off`이면** Turbo를 계속 꺼 둡니다.
   **`mode = lpm`이면** kext를 쓰지 않고 저전력 모드를 한 번 켭니다. 이때 1, 3, 4번은 해당하지 않습니다 ([저전력 모드](#저전력-모드-mode--lpm) 참고).
3. **잠자기에서 깨어났을 때** Turbo가 꺼져 있어야 하는데 MSR이 초기화되어 있으면 kext를 다시 로드합니다.
4. **다른 프로그램이나 사용자가 kext를 직접 로드·언로드하면** 수동 전환으로 보고 30분 동안 자동 제어를 멈춥니다.
   `mode = off`일 때는 수동으로 바꾼 상태를 재부팅할 때까지 그대로 둡니다.

실제 Turbo 상태는 root 권한 없이 `CPUID.06H:EAX[1]`로 확인합니다(38번 비트가 설정되어 있으면 0).
kext가 로드되어 있는데도 CPU가 Turbo를 쓸 수 있다고 보고하면 kext를 다시 로드합니다.

## 자동 제어

SMC에서 읽는 값은 다음과 같습니다. 모두 15초 지수이동평균을 적용합니다.

| 신호 | SMC 키 | 설명 |
|---|---|---|
| 온도 | `TCXC` (없으면 `TCMX`) | PECI로 읽는 CPU 패키지 온도 (`TCMX`는 가장 뜨거운 코어) |
| 팬 | `F*Ac`, `F*Mn`, `F*Mx` | 가장 빠른 팬의 속도를 최소~최대 범위 안의 %로 환산 |
| CPU 전력 | `PC0R` | CPU 레일 전력 (W) |

| 전환 | 조건 (하나만 만족해도 전환) |
|---|---|
| **ON → OFF** | **A.** 평균 온도 ≥ 92°C가 20초 지속<br>**B.** 평균 팬 속도 ≥ 90%이고 평균 온도 ≥ 85°C인 상태가 20초 지속<br>**C.** 순간 온도 ≥ 99°C가 30초 지속 (최소 유지 시간과 수동 전환 상태를 무시)<br>A와 B는 Turbo가 켜진 지 60초가 지난 뒤에만 적용 |
| **OFF → ON** | **1.** 평균 온도 ≤ 72°C, 평균 팬 속도 ≤ 60%, 평균 CPU 전력 ≤ 20 W인 상태가 120초 지속<br>**2.** 평균 온도 ≤ 68°C, 평균 CPU 전력 ≤ 10 W인 상태가 300초 지속 (**팬은 보지 않음**)<br>Turbo가 꺼진 지 300초가 지난 뒤에만 적용. 켠 뒤 10분 안에 다시 꺼지면 이 시간을 2배로 늘림 (최대 30분, 30분마다 한 단계씩 줄어듦) |

CPU 온도를 3번 연속 읽지 못하면 안전을 위해 Turbo를 끕니다.

### 기본값을 고른 이유

공개된 측정 자료와, 기준 기기(16인치 MacBook Pro 2019, i9-9980HK, Tjmax 100°C)에서 직접 측정한 값을 바탕으로 정했습니다.

- **끄는 온도와 켜는 온도를 20°C 띄웠습니다 (92°C / 72°C).**
  같은 부하에서도 Turbo를 켜느냐 끄느냐만으로 온도가 12~25°C 달라집니다 (측정 사례: 90°C / 65°C, 82 W / 31 W).
  간격이 이보다 좁으면 부하가 계속되는 동안 꺼짐 → 식음 → 켜짐 → 뜨거워짐이 반복됩니다.
- **Turbo를 끈 상태에서 최대 부하를 걸면 온도는 약 85°C에서 안정되고 팬은 100%로 돕니다.**
  72°C보다 충분히 높으므로 작업이 끝날 때까지 Turbo는 꺼진 채로 유지됩니다.
- **95~100°C까지 잠깐 오르는 것은 정상입니다.** Intel은 Tjmax까지를 정상 동작으로 봅니다.
  그래서 순간값이 아니라 평균값과 지속 시간으로 판단합니다. 30초짜리 빌드 정도로는 Turbo가 꺼지지 않습니다.
- **Turbo를 다시 켜는 데 낮은 팬 속도를 필수 조건으로 두지 않았습니다.**
  외장 모니터를 연결하면 dGPU가 약 18 W를 쓰는 탓에, CPU가 63°C까지 식어도 팬이 99~100%에 머물렀습니다 (10분 측정).
  그래서 규칙 2는 팬을 보지 않습니다.
- **작업이 끝났는지는 CPU 전력으로 판단합니다.**
  Turbo를 끄면 같은 작업도 온도가 내려가므로, 온도만으로는 "작업이 끝났다"와 "기본 클럭으로 아직 돌고 있다"를 구분할 수 없습니다.
  전력은 차이가 분명합니다 (최대 부하 약 44 W, 유휴 약 5 W).
- **팬이 거의 최대로 도는 중간 부하에서도 Turbo를 끕니다 (규칙 B).** 조용함을 우선한 선택입니다.
  성능이 더 중요하면 `off_fan_min_temp`를 88 정도로 올리세요.

## 요구 사항

- Intel Mac (x86_64)
- **SIP가 켜진 상태에서 로드되는 단 하나의 `DisableTurboBoost.kext` 빌드 사본.** 이 kext에는 서명이 없고, Apple은 그중 한 빌드만 예외로 허용합니다. 조건과 그 빌드의 해시는 [kext 참고](#kext-참고)에 있습니다.
  이 저장소는 kext를 포함하지 않으며, 스크립트도 kext를 내려받지 않습니다. **사본은 직접 준비해야 합니다.**
  kext가 이미 Mac에 로드되어 있거나 `scripts/install-kext.sh`가 찾아보는 폴더에 그 빌드의 사본이 있으면 더 준비할 것이 없습니다.
  이 kext를 한 번도 쓴 적이 없는 Mac이라면 정확히 그 빌드의 사본을 먼저 직접 구해야 합니다. 스크립트는 사본을 해시와 대조한 뒤에 설치합니다 ([설치](#설치) 참고).
  kext를 처음 로드하기 전에 시스템 설정 → 개인정보 보호 및 보안에서 한 번 승인하고 재시동해야 합니다.
- Xcode 또는 Command Line Tools (빌드용)

`mode = lpm`은 kext도, kext 승인도 필요 없습니다. 아래 2단계를 건너뛰고 `sudo ./scripts/install.sh --mode lpm`으로 설치하세요.

## 설치

### 1. 빌드

```sh
make        # 일반 사용자 권한으로 빌드
make test   # (선택) 시뮬레이션과 설정 테스트
```

아래의 두 설치 스크립트는 여기서 빌드한 실행 파일을 사용하므로 빌드를 먼저 합니다.

### 2. kext 설치 (이미 로드되어 있거나 `mode = lpm`이면 건너뜀)

DisableTurboBoost kext가 이미 로드되어 있는지는 다음 명령으로 확인합니다.

```sh
./build/mac-turbo-thermostatd --find-kext  # kext 경로를 출력, 로드된 것이 없으면 아무것도 출력하지 않음
```

경로가 출력되면 3단계로 넘어가 그 kext를 그 자리에서 그대로 써도 됩니다.
그 kext가 앞으로 지울 앱의 폴더에 있다면, 먼저 `install-kext.sh`를 실행해 `/Library/Extensions`로 복사합니다(아래 참고). 경로가 출력되지 않으면 다음을 실행합니다.

```sh
sudo ./scripts/install-kext.sh                               # 이 Mac에서 사본을 찾음
sudo ./scripts/install-kext.sh /경로/DisableTurboBoost.kext  # 또는 직접 준비한 사본을 설치
```

이 스크립트는 아무것도 내려받지 않고, 이미 Mac에 있는 사본만 설치합니다. 인자가 없으면 `/Library/Extensions`, `/Applications`, `/Library/Application Support`와
사용자의 `~/Downloads`, `~/Applications`에서 예외 목록 빌드와 일치하는 `DisableTurboBoost*.kext`를 찾습니다.
찾지 못하면 멈추고 경로를 요구합니다. 그 빌드의 사본을 직접 구해 위치를 인자로 넘기세요.

어느 경우든 예외 목록 빌드의 파일 세 개를 수정 없이 root만 접근할 수 있는 임시 폴더로 복사한 뒤, 그곳에서 [kext 참고](#kext-참고)의 SHA-256과 비교합니다. 다르면 거부합니다.
원본의 다른 파일(`.DS_Store` 등)은 복사하지 않습니다. 검사를 통과한 번들을 `root:wheel` 소유로 `/Library/Extensions/DisableTurboBoost.kext`에 옮긴 뒤 macOS에 로드를 요청합니다.
DisableTurboBoost kext가 다른 폴더(예: 어떤 앱이 설치한 폴더)에서 이미 로드되어 있으면, 대상 위치에 사본이 아직 없는 한 로드된 kext를 복사해 같은 방식으로 검사하고, 다시 로드하지는 않습니다. 데몬은 다음 시작부터 새 사본을 로드합니다.
기준 기기에서는 이렇게 복사한 사본이 그 뒤 새 승인이나 재시동 없이 로드되었습니다. macOS가 승인을 kext의 해시로 기록하기 때문입니다.
로드된 kext를 관리하는 앱이 있다면 3단계 전에 그 앱을 종료하고 로그인 항목에서 빼세요. 앱이 종료되면서 kext를 언로드할 수 있습니다.
이렇게 옮긴 뒤에도 macOS가 kext의 위치를 원래 폴더로 계속 보고할 수 있습니다. 그 폴더를 지우고 나면 `--find-kext`는 경로를 출력하지 않고 그 폴더가 더 이상 없다고 알립니다. 데몬은 설정된 경로에서 kext를 로드하므로 영향이 없습니다.

처음에는 승인하기 전까지 macOS가 kext를 차단합니다.

1. 시스템 설정 → 개인정보 보호 및 보안을 열고 보안 섹션까지 내려가, 차단된 시스템 소프트웨어("Legacy Developer"로 표시됨)를 허용합니다. 암호를 물으면 입력합니다.
2. macOS가 요청하면 재시동합니다.

재시동한 뒤에는 스크립트를 다시 실행할 필요 없이 3단계로 넘어갑니다.
이미 승인된 kext라면 바로 로드되어 Turbo가 꺼지며, 재시동할 필요가 없습니다.

옵션은 다음과 같습니다.

- `--dest /절대/경로.kext`: 다른 위치에 설치합니다. 같은 경로를 `install.sh`에 `--kext`로 넘깁니다.
- `--no-load`: macOS에 로드를 요청하지 않고 설치만 합니다.
- `--any`: 예외 목록 빌드와 일치하지 않는 빌드도 받아들입니다 ([nanoant 소스를 직접 빌드하면](#nanoant-소스를-직접-빌드하면) 참고).

### 3. 데몬 설치

```sh
sudo ./scripts/install.sh              # 설치하고 바로 실행
sudo ./scripts/install.sh --mode lpm   # 또는: kext 대신 저전력 모드
sudo ./scripts/install.sh --no-menu    # 메뉴 막대 아이콘 없이 (이후에도 유지, --menu로 다시 설치)
```

`--mode auto|off|lpm`은 설정 파일에 그 모드를 기록합니다. 이미 있는 설정 파일이면 다른 설정은 그대로 둡니다. 이 옵션이 없으면 기존 설정의 모드를 유지하고, 새로 설치할 때는 `auto`를 씁니다.
`mode = lpm`이면 설치할 때 kext가 없어도 됩니다. 먼저 이 macOS에 저전력 모드 설정이 있는지 확인합니다. kext 경로를 이미 알고 있거나(아래 1~3번) 지금 로드된 kext가 있으면, 나중에 모드를 바꿀 때 쓸 수 있게 그 경로를 기억해 둡니다.

`auto`와 `off`에서 `install.sh`는 다음 순서로 kext를 고릅니다.

1. `--kext /절대/경로/DisableTurboBoost.kext`로 지정한 경로
2. 이미 있는 `/usr/local/etc/mac-turbo-thermostat.conf`의 `kext =`
3. 이전 설치에서 데몬에 넘긴 kext (설치된 LaunchDaemon plist에서 읽음)
4. `install-kext.sh`가 설치하는 위치인 `/Library/Extensions/DisableTurboBoost.kext`
5. 경로와 상관없이 이미 로드되어 있는 DisableTurboBoost kext

고른 kext가 예외 목록 빌드와 일치하지 않으면 경고합니다.
kext를 찾지 못하면 위 절차를 안내하고, 터미널에서 실행한 경우 `install-kext.sh`를 대신 실행할지 묻습니다. 그 뒤에 `install.sh`를 다시 실행합니다.
데몬은 kext의 번들 ID를 kext에서 직접 읽으므로 따로 설정할 것이 없습니다.

설치되는 파일은 다음과 같습니다.

| 항목 | 경로 |
|---|---|
| 실행 파일 | `/usr/local/libexec/mac-turbo-thermostatd` |
| 설정 | `/usr/local/etc/mac-turbo-thermostat.conf` (이미 있으면 유지하며, 설치 전에 새 버전으로 검사) |
| LaunchDaemon | `/Library/LaunchDaemons/io.github.yourbestdeveloper.mac-turbo-thermostat.plist` |
| 로그 | `/var/log/mac-turbo-thermostat.log` |
| 저장해 둔 저전력 모드 설정 | `/var/db/mac-turbo-thermostat.lpm` (`mode = lpm`이 적용될 때 데몬이 만들고, `lpm`에서 벗어나거나 제거할 때 지움) |
| 메뉴 막대 아이콘 | `/usr/local/libexec/mac-turbo-thermostat-menu`, `/Library/LaunchAgents/io.github.yourbestdeveloper.mac-turbo-thermostat.menu.plist`로 실행 (`--no-menu`이면 설치하지 않으며, 이 선택은 `/usr/local/etc/mac-turbo-thermostat.nomenu`에 남음) |
| 아이콘이 읽는 데몬 상태 | `/var/run/mac-turbo-thermostat.status` (데몬이 실행 중이면 `interval`초(기본 2초)마다 새로 씀) |

설치하면 macOS가 "백그라운드 항목이 추가됨" 알림을 띄울 수 있습니다.

> 같은 kext를 로드·언로드하는 다른 앱이 로그인 항목으로 실행되고 있으면 이 데몬과 동작이 겹칩니다.
> 그런 앱은 로그인 항목에서 빼고, 수동으로 전환할 때만 실행하세요.

## 설정

모든 항목과 설명은 [`config/mac-turbo-thermostat.conf`](config/mac-turbo-thermostat.conf)에 있습니다. 설치된 설정 파일은 `/usr/local/etc/mac-turbo-thermostat.conf`입니다. 수정한 뒤 다음 명령으로 검사하고 적용합니다.

```sh
/usr/local/libexec/mac-turbo-thermostatd --check-config     # 검사
sudo launchctl kill HUP system/io.github.yourbestdeveloper.mac-turbo-thermostat   # 재시작 없이 다시 읽기
```

| 목적 | 바꿀 설정 |
|---|---|
| 항상 Turbo OFF | `mode = off` |
| kext 없이 사용 | `mode = lpm` ([저전력 모드](#저전력-모드-mode--lpm) 참고) |
| 더 조용하게 | `off_temp`, `on_temp`, `off_fan_pct`, `off_fan_min_temp`를 낮춤 |
| 성능 우선 | 위 값들을 높임 |
| 다른 kext 사용 | `kext = /절대/경로` (데몬 재시작 필요) |

- 켜는 온도와 끄는 온도는 **최소 18~20°C** 띄우세요.
- 잘못된 설정은 거부됩니다. 예: `on_temp ≥ off_temp`, `idle_on_temp > on_temp`, `critical_temp ≤ off_temp`, 범위를 벗어난 값, `nan`, 알 수 없는 키.
  - 실행 중에 다시 읽은 설정이 거부되면 이전 설정을 그대로 씁니다.
  - 부팅할 때 설정이 잘못되어 있으면 `mode = off`로 동작합니다 (Turbo OFF).
- `mode`를 바꾸면 수동 전환 상태가 초기화됩니다. `off → auto`는 바로 자동 제어를 시작하고, `auto → off`는 바로 Turbo를 끕니다.
  `lpm`으로 바꾸면 저전력 모드를 켜고 kext를 언로드합니다. `lpm`에서 다른 모드로 바꾸면 먼저 kext로 Turbo를 끄고, 그다음 저전력 모드를 원래 설정으로 되돌립니다. Turbo를 끌 수 없으면(예: kext가 없을 때) 끌 수 있을 때까지 저전력 모드를 켜 둡니다.

## 저전력 모드 (`mode = lpm`)

`mode = lpm`이면 데몬은 kext를 쓰지 않습니다. 대신 macOS 저전력 모드를 모든 전원(전원 어댑터, 배터리, UPS)에 대해 한 번 켭니다. 시스템 설정 → 배터리 → 저전력 모드와 같은 설정입니다.
그러면 XCPM이 CPU 배율을 `machdep.xcpm.lpm_plimit_max_100mhz_ratio`로 제한합니다. 기준 기기에서는 26, 즉 2.6 GHz입니다.
kext를 로드할 수 없는 Mac이거나 커널 확장을 설치하고 싶지 않을 때 쓰세요.
저전력 모드 설정이 있는 Mac에서만 동작합니다(`pmset -g custom` 출력에 `lowpowermode`가 있어야 함). 설정이 없으면 `install.sh --mode lpm`은 설치하지 않고 멈춥니다. 설정을 바꾸지 못하면 데몬은 오류를 로그에 남기고 30초마다 다시 시도하며, 그동안 kext가 있으면 kext로 Turbo를 꺼 둡니다.

```sh
sudo ./scripts/install.sh --mode lpm   # 새로 설치하거나, 기존 설치를 이 모드로 전환
```

설정 파일에 `mode = lpm`을 적고 다시 읽게 해도 됩니다.

| | kext (`auto`, `off`) | 저전력 모드 (`lpm`) |
|---|---|---|
| CPU 상한 (기준 기기) | 기본 클럭 2.4 GHz (Turbo 완전히 끔) | 2.6 GHz (XCPM의 저전력 모드 상한) |
| kext, SIP 예외, 승인 | 필요 | 필요 없음 |
| 온도에 따른 전환 | 있음 (`auto`) | 없음: 항상 켜 둠 |
| 부작용 | 없음 | 아래 표 참고 |

데몬의 동작:

- **먼저 원래 설정을 저장합니다.** 처음 바꾸기 전에 전원별 저전력 모드 설정을 `/var/db/mac-turbo-thermostat.lpm`에 기록합니다.
  `mode`를 `auto`나 `off`로 바꾸거나 `uninstall.sh`를 실행하면 전원별로 그 설정을 되돌립니다. 저전력 모드가 아직 켜져 있는 전원은 원래 설정으로 돌아가고, 사용자가 직접 끈 전원은 꺼진 채로 둡니다.
- **온도에 따라 저전력 모드를 켜고 끄지 않습니다.** 전환할 때마다 시스템 전체에 눈에 띄는 변화가 생기므로(아래 표), 한 번 켜고 그대로 둡니다.
- **데몬이 다시 시작될 때까지는 사용자가 바꾼 상태를 따릅니다.** 사용자가 저전력 모드를 끄면 데몬은 로그만 남기고, 재부팅 등으로 다음에 시작할 때 다시 켭니다.
- **kext를 쓰지 않습니다.** `lpm`이 적용될 때 DisableTurboBoost kext가 로드되어 있으면 언로드합니다.
- **설정이 유지됩니다.** 데몬이 멈춰도 macOS는 잠자기와 재부팅 뒤에도 저전력 모드를 켜 둡니다. 데몬을 멈추면 켜진 채로 남고, 제거하면 원래 설정으로 돌아갑니다.
- 부팅할 때 설정이 잘못되어 있으면 데몬은 `mode = off`(kext로 Turbo OFF)로 동작하고 저전력 모드는 그대로 둡니다. 파일을 고치고 다시 읽게 하면 그 파일의 모드가 적용되고, `auto`나 `off`이면 저전력 모드도 원래 설정으로 돌아갑니다.

저전력 모드는 CPU 상한 말고도 여러 가지를 바꿉니다. 아래는 Intel Mac에서 예상되는 영향입니다. 기준 기기에서 저전력 모드를 켜고 측정한 결과가 아니라 Apple 문서, macOS 15 시스템 파일 분석, 사용자 보고를 바탕으로 정리했습니다.

| 영역 | 예상되는 영향 |
|---|---|
| 디스플레이 | 내장 디스플레이가 어두워집니다. 외장 디스플레이의 밝기와 주사율은 그대로입니다. |
| 독립 GPU (dGPU) | macOS가 GPU에 저전력 모드를 요청합니다. 사용자 보고에 따르면 유휴 GPU 전력이 약 18 W에서 5 W로 줄지만, 모든 디스플레이가 60 Hz일 때만 그렇습니다. 주사율이 더 높으면 효과가 작거나 없습니다. |
| Safari | 애니메이션이 30 fps로 제한되고 동영상이 자동 재생되지 않습니다. 다른 브라우저와 앱은 영향을 받지 않습니다. |
| 백그라운드 작업 | Spotlight 색인, 백업, 업데이트 같은 유지 관리 작업이 미뤄집니다. iCloud 사진 동기화가 멈추고 Handoff가 꺼집니다. |
| 메뉴 막대 | 배터리 아이콘이 노란색으로 바뀝니다. |
| 팬 | CPU 상한이 낮아진 만큼만 간접적으로 조용해집니다. |

`lowpowermode`는 `man pmset`에 문서화되어 있지 않으므로 macOS 업데이트로 동작이 바뀔 수 있습니다.
내 Mac에서의 효과를 확인하려면 저전력 모드를 켰을 때와 껐을 때의 `--monitor 2`([상태 확인](#상태-확인) 참고) 출력을 비교해 보세요.

## 상태 확인

```sh
./scripts/status.sh                                    # Turbo, 데몬, 센서, 최근 로그
sudo ./scripts/status.sh                               # + 모든 코어에 부하를 걸고 실제 주파수 측정
/usr/local/libexec/mac-turbo-thermostatd --monitor 2   # 온도·팬·전력과 평균값을 실시간으로 (root 불필요)
/usr/local/libexec/mac-turbo-thermostatd --status      # Turbo와 저전력 모드 상태 (종료 코드 0 = Turbo OFF, 1 = ON)
```

`mode = lpm`이면 `--status`는 Turbo를 ON으로 표시하고 종료 코드도 1입니다(저전력 모드는 Turbo를 끄지 않고 클럭만 제한합니다). 둘째 줄에는 `Low Power Mode ON`과 상한이 나옵니다.

로그(`/var/log/mac-turbo-thermostat.log`)에는 전환할 때마다 이유와 센서 값이 기록되고, `auto` 모드에서는 10분마다 상태 요약이 한 줄씩 남습니다.

## 메뉴 막대 아이콘

`install.sh`는 로그인하는 모든 사용자의 메뉴 막대에 아이콘도 추가합니다. 아이콘은 데몬의 상태를 보여 주기만 할 뿐 Turbo를 직접 바꾸지 않으며, root 권한 없이 실행됩니다.

| 아이콘 | 의미 |
|---|---|
| 번개 | Turbo ON |
| 사선이 그어진 번개 | Turbo OFF |
| 나뭇잎 | `mode = lpm`이고 저전력 모드가 켜져 있음 |
| 경고 삼각형 | 확인 필요: 데몬이 실행 중이 아니거나 응답하지 않음, Turbo를 아직 끄지 못해 다시 시도하는 중, `mode = lpm`이 저전력 모드를 켜지 못함, 또는 설정 파일이 잘못됨 |

표시하는 상태는 CPU가 보고하는 값(CPUID)이므로, 다른 앱이 Turbo를 바꿔도 정확합니다.
이 Mac에서 CPUID가 kext 상태를 따르지 않는다고 데몬이 판단한 경우에는 데몬이 파악한 상태를 대신 표시합니다.
메뉴에는 다음이 나옵니다.

- Turbo가 지금 상태가 된 이유와 시점 (예: `hot · 7 min ago`, `changed outside this daemon`)
- 모드, 그리고 수동 전환 뒤 자동 제어가 다시 시작되는 시각
- `auto` 모드에서는 CPU 온도(현재값과 평균), 팬 속도, CPU 전력, 그리고 Turbo를 끄고 다시 켜는 기준 온도
- `auto` 모드에서 Turbo가 꺼져 있으면, 다시 켜질 수 있는 가장 이른 시각
- 저전력 모드가 켜져 있으면 그 상태와 CPU 상한

**Show Temperature in Menu Bar**를 켜면 `auto` 모드에서 데몬이 실행 중일 때 아이콘 옆에 평균 CPU 온도가 나옵니다. **Open Log**는 데몬 로그를 콘솔 앱에서 엽니다. **Quit Menu Bar Icon**은 다음 로그인 때(또는 `install.sh`를 다시 실행할 때)까지 아이콘만 숨기며 데몬에는 영향이 없습니다.

아이콘을 완전히 없애려면 `sudo ./scripts/install.sh --no-menu`를 실행하세요. 그 뒤로는 `install.sh`를 다시 실행해도 `--menu`를 주기 전까지 아이콘을 설치하지 않습니다.
`install.sh`를 실행할 때마다 그렇듯 데몬이 재시작됩니다. 수동 전환 상태가 초기화되고, `mode = lpm`이 아니면 Turbo도 다시 OFF로 시작합니다.

아이콘은 `/var/run/mac-turbo-thermostat.status`를 읽습니다. 데몬은 확인할 때마다(`interval`초 간격, 기본 2초) 이 파일을 새로 쓰고, 부팅할 때나 잠자기에서 깨어난 뒤 Turbo 끄기를 다시 시도하는 동안에도 씁니다.
파일이 없거나 파일을 쓴 데몬 프로세스가 없으면 데몬이 실행 중이 아니라고 표시합니다.
프로세스는 있는데 파일이 15초(또는 5 × `interval` 중 더 긴 시간) 넘게 갱신되지 않았으면 데몬이 응답하지 않는다고 표시합니다. 다만 잠자기에서 깨어난 뒤 60초 동안은 데몬이 다음에 확인할 때까지 마지막으로 기록된 상태를 그대로 표시합니다.
두 경우 모두 Turbo 상태는 `mac-turbo-thermostatd --status`로 확인합니다.

## 제거

```sh
sudo ./scripts/uninstall.sh                 # 데몬만 제거 (현재 Turbo 상태 유지)
sudo ./scripts/uninstall.sh --enable-turbo  # 데몬을 제거하고 Turbo를 켬
sudo ./scripts/uninstall.sh --purge         # 데몬을 제거하고 설정과 로그를 삭제
```

두 옵션은 함께 쓸 수 있습니다. 어느 경우든 메뉴 막대 아이콘도 함께 지웁니다. kext 자체는 지우지 않습니다.
`mode = lpm`이 저전력 모드를 바꿔 두었다면, 옵션과 상관없이 `uninstall.sh`가 원래 설정으로 되돌립니다(사용자가 직접 저전력 모드를 끈 전원은 꺼진 채로 둡니다).

## 테스트

`make test`는 두 가지를 실행합니다.

- 시뮬레이션: 데몬의 제어 코드는 그대로 쓰고 센서·kext·시계만 가짜로 바꿔 실행합니다. 열 모델은 기준 기기의 측정값으로 보정했습니다.
- 설정 파서 회귀 테스트

시뮬레이션 결과 (따로 적지 않은 경우 기본 설정):

| 시나리오 | 결과 |
|---|---|
| 부팅 후 유휴 | 300초 뒤 ON |
| 30분 최대 부하 | 58초 뒤 OFF, 부하 중 전환 1회, 부하가 끝나고 188초 뒤 ON |
| 2분마다 30초 빌드 | 전환 0회 (계속 ON) |
| 60분 중간 부하 | 규칙 B로 1회 OFF, 부하가 끝나고 120초 뒤 ON |
| 팬 100% 고정 (외장 모니터) | 유휴 시 300초 뒤 ON (규칙 2) |
| Turbo ON이면 뜨겁고 OFF이면 식는 부하 | 60분 동안 전환 5회 (backoff) |
| 켜진 직후 최대 부하 (`min_on` 600초) | 63초 뒤 규칙 C로 OFF |
| 최대 부하 중 10초마다 온도 읽기 1회 실패 | 영향 없음 (58초 뒤 OFF) |
| 수동 전환, 센서 끊김, MSR 초기화, 부팅 시 kext 로드 실패, `mode` 변경 | 의도한 대로 동작 |
| `mode = lpm`: kext를 로드하지 않고 한 번 켜기, 로드된 kext 언로드, 사용자의 수동 변경, `auto`·`off`와의 전환, 이전 `lpm`이 남긴 설정, `pmset` 실패(한 전원만 실패하는 경우 포함), `lpm`에서 벗어날 때 kext 로드 실패, 저전력 모드 설정이 없는 macOS, 부팅 시 잘못된 설정과 그 뒤의 수정 | 의도한 대로 동작 |

`pmset -g custom` 출력을 읽는 방식도 파서 테스트로 확인하고, 메뉴 막대 아이콘이 읽는 상태 파일도 따로 테스트합니다.

실제 기기에서는 macOS 15.7, SIP가 켜진 기준 기기에서 앱 폴더에 있던 로드된 kext 옮기기, 설치, 자동 전환, 잠자기와 깨우기, 재시동, 메뉴 막대 아이콘을 시험했습니다.
`mode = lpm`은 아직 실제 기기에서 시험하지 않았습니다.

## kext 참고

### SIP가 켜진 상태에서 로드되는 조건

이 kext에는 서명이 없습니다. 그런데도 SIP가 켜진 상태에서 로드되는 것은 **Apple이 특정 빌드를 해시로 예외 처리해 두었기 때문입니다.**
Apple의 `/Library/Apple/System/Library/Extensions/AppleKextExcludeList.kext`에는 `OSKextSigExceptionHashList`라는 목록이 있고,
여기에 다음 항목이 들어 있습니다.

```
f5b755b280b4e501bacd72362f0bb26d006d1762 = <번들 ID> 0.0.1
```

이 해시는 `kext_tools`가 번들 전체에 대해 계산하는 ad-hoc cdhash입니다. 기준 기기에 있는 이 빌드의 사본이 이 해시와 정확히 일치하며,
번들 폴더 이름을 바꿔도 일치하는 것을 확인했습니다.

- **번들 안의 파일은 하나도 바꾸면 안 됩니다.** 남아 있는 `Contents/Info.plist~` 하나만 지워도 해시가 달라져 예외 목록에서 벗어납니다.
  `codesign`으로 서명해도 마찬가지입니다.
- **경로, 폴더 이름, 소유자, 확장 속성은 해시에 영향을 주지 않습니다.** 다만 로드하려면 소유자가 `root:wheel`이어야 합니다.
- **사용자 승인도 같은 해시로 기록됩니다** (`/var/db/SystemPolicyConfiguration/UAKL.plist`).

예외 목록에 있는 빌드의 파일별 SHA-256은 다음과 같습니다. 번들에는 이 세 파일만 있어야 합니다.

| 파일 | SHA-256 |
|---|---|
| `Contents/MacOS/DisableTurboBoost` | `f81f003ccd5827122a41c39bddb78e4ffff37d84718a647dbd5fc3c6a92f987c` |
| `Contents/Info.plist` | `1de21bfa5521f32055f6b91a56552aa062e412ba517f9968a9bd2076cc1eee28` |
| `Contents/Info.plist~` | `a8aac919a47fb74339ac09366161efb90cc22dba0926d23413bd0ec615ffff06` |

`install-kext.sh`는 `--any`를 붙이지 않는 한 이 값과 다른 번들을 거부하고, `install.sh`는 경고만 합니다.
이 저장소는 이 빌드를 제공하지 않으므로, 아직 이 빌드가 없는 Mac에서는 사본을 직접 준비해야 합니다.

### 새 Mac에 설치할 때

`scripts/install-kext.sh`가 아래 1~2단계를 대신 수행합니다 ([설치](#설치) 참고). 위 해시와 일치하는 번들로 같은 작업을 직접 하려면 다음 순서를 따릅니다.

1. root 소유 위치(예: `/Library/Extensions/`)에 수정 없이 복사합니다. `ditto`나 `cp -R`을 쓰고 `sudo chown -R root:wheel <경로>`로 소유자를 바꿉니다.
2. `sudo kmutil load -p <경로>`를 실행합니다.
3. 시스템 설정 → 개인정보 보호 및 보안에서 허용하고 재시동합니다.
4. `sudo ./scripts/install.sh --kext <경로>`로 데몬을 설치합니다. 경로가 `/Library/Extensions/DisableTurboBoost.kext`이면 `--kext`는 생략해도 됩니다.

참고: 이 절차와 `install-kext.sh`는 모두 위 메커니즘에서 도출한 것이며, 새 Mac에서 처음부터 끝까지 시험해 보지는 않았습니다.

### nanoant 소스를 직접 빌드하면

현재 Xcode로도 빌드는 됩니다. 하지만 직접 빌드한 결과물은 해시가 달라 예외 목록에 없으므로, **SIP가 켜진 상태에서는 로드되지 않고 승인 버튼도 나오지 않습니다.**
사용하려면 다음 중 하나가 필요합니다.

- Apple이 발급한 kext 서명용 Developer ID 인증서와 공증
- 복구 모드에서 `csrutil enable --without kext` 실행 (보안이 약해짐)

그다음 `sudo ./scripts/install-kext.sh --any /경로/DisableTurboBoost.kext`로 설치합니다.

### kext 없이 쓰기

예외 목록에 있는 빌드를 구할 수 없거나 커널 확장을 로드하고 싶지 않다면 [`mode = lpm`](#저전력-모드-mode--lpm)을 쓰세요.

### 그 밖의 주의 사항

- **AuxKC 항목은 kext 경로에 묶여 있습니다.** 이미 설치된 kext 폴더를 옮기거나 지우지 마세요.
- **같은 kext를 다루는 다른 앱과 충돌할 수 있습니다.** 그런 앱이 종료하거나 잠자기에서 깨어날 때 kext를 언로드·재로드하면, 데몬은 이를 수동 전환으로 보고 30분 동안 자동 제어를 멈춥니다.
- **Apple이 예외 목록에서 이 항목을 빼면 kext를 로드할 수 없게 됩니다.** macOS를 업데이트한 뒤에는 `./scripts/status.sh`로 확인하세요.

## 파일

| 경로 | 설명 |
|---|---|
| `src/mac-turbo-thermostatd.c` | 데몬: 제어 로직, kext 제어, 전원 이벤트 |
| `src/smc.c`, `src/smc.h` | AppleSMC 읽기 (온도, 팬, 전력) |
| `src/menu/main.swift` | 메뉴 막대 아이콘 (데몬의 상태 파일을 읽음) |
| `config/mac-turbo-thermostat.conf` | 기본 설정과 근거 |
| `launchd/io.github.yourbestdeveloper.mac-turbo-thermostat.plist` | LaunchDaemon 정의 |
| `launchd/io.github.yourbestdeveloper.mac-turbo-thermostat.menu.plist` | 메뉴 막대 아이콘의 LaunchAgent 정의 |
| `scripts/install-kext.sh` | 직접 준비했거나 이미 Mac에 있는 kext 사본을 검사해 `/Library/Extensions`에 설치 |
| `scripts/install.sh`, `scripts/uninstall.sh` | 데몬과 메뉴 막대 아이콘 설치·제거 |
| `scripts/status.sh` | Turbo 상태, 데몬, 센서, 최근 로그 표시 |
| `tests/` | 시뮬레이션과 설정 파서 테스트 (`make test`) |

## 라이선스와 출처

mac-turbo-thermostat은 [MIT 라이선스](LICENSE)로 배포됩니다.

이 프로젝트는 [DisableTurboBoost.kext](https://github.com/nanoant/DisableTurboBoost.kext)
(Copyright © 2012 Adam Strzelecki, MIT License)로 Turbo Boost를 제어합니다. 이 저장소에는 kext 바이너리도 소스 코드도 들어 있지 않으며, 스크립트가 이를 내려받지도 않습니다.
