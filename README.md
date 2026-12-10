# Bitwise SSHTV Client

Текстовый SSH/SFTP-клиент на C++17 для Windows 10/11 x64 и Linux.
Интерфейс использует Turbo Vision. SSH и SFTP работают через libssh,
терминал внутри окна — через libvterm.

## Управление

- **F2** открывает SSH-терминал. **F3** открывает двухпанельный SFTP.
- **F4** загружает TOML-профиль. **F6** сохраняет его в текущий файл, а **Shift+F6** открывает Save profile as…
- **F8** открывает журнал. В активном SSH-окне для журнала используется **Ctrl+F8**.
- **Options → Colors** открывает штатный редактор палитры Turbo Vision для приложения.
  Терминал по умолчанию использует зелёный RGB(0, 255, 0) на чёрном фоне и отображает
  цвета, которые задают удалённые программы.
- **Help → About** показывает сведения о версии.
- В SFTP слева расположены локальные файлы, справа — сервер. **Tab** меняет панель,
  **Enter** открывает каталог, **F7** задаёт путь выбранной панели, **F5** копирует
  выбранный обычный файл в другую панель. **F8** или **Delete** в левой панели
  перемещает выбранный файл или каталог в системную корзину. При совпадении имени передача не
  перезаписывает существующий файл.

При первом подключении приложение показывает SHA-256 отпечаток ключа сервера.
Подтверждённый ключ записывается в стандартный для libssh файл `known_hosts`.
Пароль вводится в приложении и не сохраняется в TOML.
Пример профиля:

```toml
host = 'server.example.net'
user = 'admin'
port = 22
identity = ''
```

В `identity` можно указать путь к закрытому ключу. Текущая версия поддерживает
пароль и ключ, доступный libssh без интерактивного запроса парольной фразы.
Передачи в SFTP запускаются в фоне. Рекурсивное копирование каталогов и
возобновление передач остаются за пределами этой сборки.

## Алгоритмы и проброс портов

В **Options** находятся **Key exchange**, **Host key**, **Encryption**,
**Data integrity** и **Compression**. Пробел меняет выбор, Up и Down
задают порядок предпочтения. Reset возвращает настройки по умолчанию libssh.
Доступность алгоритмов определяется библиотекой в текущей сборке.

В **Session → Edit port forwardings** добавьте правила, затем сохраните профиль.
**Session → Start port forwardings** подключается по SSH и показывает состояние
слушателей в отдельном окне. Чтобы остановить слушатели, закройте окно. Терминал
и SFTP можно открывать параллельно. Для S2C SSH-сервер должен разрешать удалённый
проброс. По умолчанию новые слушатели привязаны к 127.0.0.1.

```toml
[algorithms]
key_exchange = ['curve25519-sha256', 'curve25519-sha256@libssh.org']
compression = ['none', 'zlib@openssh.com']

[[forwardings]]
direction = 'C2S'
listen_host = '127.0.0.1'
listen_port = 8080
target_host = 'internal.example.net'
target_port = 80

[[forwardings]]
direction = 'S2C'
listen_host = '127.0.0.1'
listen_port = 9090
target_host = '127.0.0.1'
target_port = 3000
```

## Сборка

Сборка скачивает зафиксированную ревизию Turbo Vision и исходники libvterm.
Для локальной рабочей копии Turbo Vision укажите `-DTVISION_SOURCE_DIR=путь`.
Если системный toml++ не найден, CMake загрузит его исходники.

### Windows 10/11 x64

Нужны Visual Studio 2022 с компонентами C++, CMake и vcpkg.

```powershell
vcpkg install 'libssh[zlib]:x64-windows-static-md' tomlplusplus:x64-windows-static-md
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DCMAKE_TOOLCHAIN_FILE=C:/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build --config Release
.\build\Release\bitwise_sshtv.exe
```

Готовая локальная сборка хранится в `bin/bitwise_sshtv.exe`. Каталог `bin`
исключён из Git.

### Debian и CentOS Stream

Debian 12 или новее:

```sh
sudo apt install build-essential cmake git pkg-config libncurses-dev libssh-dev libtomlplusplus-dev libglib2.0-dev
```

На CentOS Stream 9 или новее нужны GCC с C++17, CMake, Git, pkgconf, ncurses-devel
libssh-devel и glib2-devel. Если пакет разработки отсутствует в подключённых репозиториях
CentOS Stream, используйте репозиторий CRB.

```sh
sudo dnf install gcc gcc-c++ cmake git pkgconf-pkg-config ncurses-devel libssh-devel glib2-devel
```

Далее на обеих системах:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
./build/bitwise_sshtv
```
