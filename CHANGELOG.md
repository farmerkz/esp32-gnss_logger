# [1.3.0](https://github.com/farmerkz/esp32-gnss_logger/compare/v1.2.0...v1.3.0) (2027-01-02)


### Features

* **api:** добавить REST API v1, спецификацию OpenAPI 3.0.3 и обновить веб-интерфейс ([1bca913](https://github.com/farmerkz/esp32-gnss_logger/commit/1bca913def07acc212cd1380a502ba67ae99a515))

# [1.2.0](https://github.com/farmerkz/esp32-gnss_logger/compare/v1.1.1...v1.2.0) (2026-12-31)


### Bug Fixes

* устранить гонки SD/Wi-Fi/GNSS и ошибки в модулях прошивки ([1c73689](https://github.com/farmerkz/esp32-gnss_logger/commit/1c73689c8faea2c660ad7501b3517b740eb94e65))


### Features

* **logging:** добавить syslog RFC 5424, выгрузку логов и исправить UBX-CFG-NAV5 и SD-безопасность ([b2e5c58](https://github.com/farmerkz/esp32-gnss_logger/commit/b2e5c58de64802a47e583b21924b1370c77b7957))
* **wigle:** добавить периодический fsync каждые 64 строки CSV ([1209683](https://github.com/farmerkz/esp32-gnss_logger/commit/1209683f67fd66d09c201e2ea7c78c6ecbee846f))

# [1.2.0-beta.2](https://github.com/farmerkz/esp32-gnss_logger/compare/v1.2.0-beta.1...v1.2.0-beta.2) (2026-12-31)


### Bug Fixes

* устранить гонки SD/Wi-Fi/GNSS и ошибки в модулях прошивки ([1c73689](https://github.com/farmerkz/esp32-gnss_logger/commit/1c73689c8faea2c660ad7501b3517b740eb94e65))


### Features

* **logging:** добавить syslog RFC 5424, выгрузку логов и исправить UBX-CFG-NAV5 и SD-безопасность ([b2e5c58](https://github.com/farmerkz/esp32-gnss_logger/commit/b2e5c58de64802a47e583b21924b1370c77b7957))

# [1.2.0-beta.1](https://github.com/farmerkz/esp32-gnss_logger/compare/v1.1.1-beta.3...v1.2.0-beta.1) (2026-08-12)


### Features

* **wigle:** добавить периодический fsync каждые 64 строки CSV ([1209683](https://github.com/farmerkz/esp32-gnss_logger/commit/1209683f67fd66d09c201e2ea7c78c6ecbee846f))

## [1.1.1](https://github.com/farmerkz/esp32-gnss_logger/compare/v1.1.0...v1.1.1) (2026-08-08)


### Bug Fixes

* **webserver:** исправить отображение статуса подключения WiFi ([d316516](https://github.com/farmerkz/esp32-gnss_logger/commit/d316516eb11de29c776bf059747baff3d67ef6aa))
* **wifi:** исправить панику при потере AP — заменить вызов httpd_stop из WiFi event task на отложенный механизм ([c67a0c8](https://github.com/farmerkz/esp32-gnss_logger/commit/c67a0c8e81567020ee1f34e5b3d19c6095b1ea60))
* **wifi:** устранить циклическую перезагрузку при обрыве связи ([7723b10](https://github.com/farmerkz/esp32-gnss_logger/commit/7723b107f5f4b7f4ccb26ba7a869185d6b1b303d))

## [1.1.1-beta.3](https://github.com/farmerkz/esp32-gnss_logger/compare/v1.1.1-beta.2...v1.1.1-beta.3) (2026-08-08)


### Bug Fixes

* **webserver:** исправить отображение статуса подключения WiFi ([d316516](https://github.com/farmerkz/esp32-gnss_logger/commit/d316516eb11de29c776bf059747baff3d67ef6aa))

## [1.1.1-beta.2](https://github.com/farmerkz/esp32-gnss_logger/compare/v1.1.1-beta.1...v1.1.1-beta.2) (2026-08-07)


### Bug Fixes

* **wifi:** устранить циклическую перезагрузку при обрыве связи ([7723b10](https://github.com/farmerkz/esp32-gnss_logger/commit/7723b107f5f4b7f4ccb26ba7a869185d6b1b303d))

## [1.1.1-beta.1](https://github.com/farmerkz/esp32-gnss_logger/compare/v1.1.0...v1.1.1-beta.1) (2026-08-06)


### Bug Fixes

* **wifi:** исправить панику при потере AP — заменить вызов httpd_stop из WiFi event task на отложенный механизм ([c67a0c8](https://github.com/farmerkz/esp32-gnss_logger/commit/c67a0c8e81567020ee1f34e5b3d19c6095b1ea60))

# [1.1.0](https://github.com/farmerkz/esp32-gnss_logger/compare/v1.0.0...v1.1.0) (2026-08-05)


### Features

* интеграция автоматического версионирования в систему сборки и UI ([038adf1](https://github.com/farmerkz/esp32-gnss_logger/commit/038adf17969d7aa41cd520cb36d01a62de7c5eef))

# Changelog

All notable changes to this project will be documented in this file.

## [1.0.0] - 2026-08-05
### Общее
* Инициализация автоматического версионирования проекта. Вся предыдущая история скрыта до внедрения Conventional Commits.
