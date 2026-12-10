# XREAL Plex

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

Клиент Plex для очков XREAL One Pro: фильмы и сериалы с вашего Plex-сервера прямо в очках,
управление только кнопками очков.

- Вкладки как на сервере: **Continue** (продолжить просмотр), библиотеки сервера
  (фильмы, сериалы), **Recently added**.
- Постеры, описание, год, длительность, рейтинг, жанры, место остановки.
- Plex отдаёт очкам HLS: H.264 8 бит до 1080p и AAC стерео. Что уже подходит, идёт без
  перекодирования; HEVC, 4K, 10 бит и слишком высокий битрейт Plex перекодирует сам
  (с Plex Pass на видеоядре сервера). Битрейт: `BITRATE=` (кбит/с, по умолчанию 8000).
- Позиция уходит в Plex каждые 10 с и при выходе: «продолжить» и отметки «просмотрено»
  общие со всеми клиентами Plex.

## Кнопки

| Кнопка | Действие |
|---|---|
| `+` / `-` | следующая / предыдущая карточка (на вкладках: другая вкладка) |
| ALT или центральная | открыть, выбрать |
| ALT дважды | назад; с вкладок — закрыть |

С первой карточки `-` переводит на строку вкладок.

## Вход

У очков нет TLS, а plex.tv работает только по HTTPS, поэтому вход делает телефон:
XREAL Stream → Plex → «Войти», код вводится на plex.tv/link. Телефон кладёт в очки
`/usrdata/opt/var/plex.conf`:

```
TOKEN=...
CLIENT=...
URL=http://192.168.0.205:32400     # адреса сервера, по порядку
URL=http://<внешний адрес>:32400
BITRATE=8000
```

С сервером очки говорят по обычному HTTP через телефон.

## Сборка

GitHub Actions (`.github/workflows/build.yml`) собирает `xreal_plex` для ARM64 тем же
способом, что и лаунчер (заглушки glibc 2.17). Установка: `xreal_plex` и `device/app.conf`
в `/usrdata/opt/packages/plex/`, лаунчер покажет пункт «Plex».

Проверка экранов на компьютере: `tools/snap.c` рисует их с настоящими данными сервера в BMP
(см. комментарий в файле).

Шрифт: GNU Unifont 8x16 (GPLv2+ с исключением для шрифтов), `tools/gen_font.py`.

## YouTube

Тот же клиент с ключом `--youtube` (пункт лаунчера `device/youtube.conf` → `/usrdata/opt/packages/youtube/app.conf`)
работает с сервисом [xreal-youtube](https://github.com/davnozdu/xreal-youtube). Адрес сервиса — в
`/usrdata/opt/var/youtube.conf` (пример: `device/youtube-service.conf`), строки `URL=http://…:27200`.
Только домашняя сеть.

## Поддержать проект

Проект делается в свободное время и бесплатно. Если он сэкономил вам время — можно отблагодарить:

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

Спонсорство по желанию: код и релизы остаются открытыми для всех.
