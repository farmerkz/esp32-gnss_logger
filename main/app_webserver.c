/**
 * @file app_webserver.c
 * @brief Встраиваемый HTTP веб-сервер (UI + маршрутизация на модульный REST API v1).
 */

#include "app_webserver.h"

#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_api.h"
#include "app_config.h"
#include "app_wifi.h"

static const char *TAG = "WEBSERVER";
static httpd_handle_t s_server = NULL;

system_checklist_t g_system_checklist = {
    .nvs_config_ok = false,
    .sd_card_ok = false,
    .gnss_ok = false,
    .wifi_ok = false
};

// ====================================================================================
// Встроенный HTML шаблон веб-интерфейса (REST API v1)
// ====================================================================================
static const char INDEX_HTML[] =
"<!DOCTYPE html><html lang=\"ru\"><head><meta charset=\"UTF-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1.0\">"
"<title>ESP32 GNSS Control</title><style>"
":root{--bg:#0f172a;--card:#1e293b;--primary:#38bdf8;--text:#f8fafc;--sub:#94a3b8;--border:#334155;--ok:#22c55e;--err:#ef4444;--warn:#eab308;}"
"*{box-sizing:border-box;margin:0;padding:0;font-family:sans-serif;}"
"body{background:var(--bg);color:var(--text);padding:14px;max-width:980px;margin:0 auto;}"
".header{display:flex;justify-content:space-between;align-items:center;gap:10px;margin-bottom:12px;flex-wrap:wrap;}"
"h1{font-size:1.25rem;color:var(--primary);}"
"h3{color:var(--primary);margin-bottom:10px;font-size:1rem;}"
"h4{color:var(--primary);margin:14px 0 8px 0;font-size:0.9rem;}"
".nav{display:flex;gap:6px;margin-bottom:12px;border-bottom:1px solid var(--border);padding-bottom:8px;flex-wrap:wrap;}"
".nav button{background:none;border:none;color:var(--sub);font-size:0.9rem;padding:6px 12px;cursor:pointer;border-radius:6px;}"
".nav button.active{background:var(--card);color:var(--primary);font-weight:bold;}"
".tab{display:none;}.tab.active{display:block;}"
".card{background:var(--card);border:1px solid var(--border);border-radius:10px;padding:14px;margin-bottom:12px;}"
".banner{background:rgba(239,68,68,0.15);border:1px solid var(--err);color:#fca5a5;padding:10px;border-radius:8px;margin-bottom:12px;font-size:0.88rem;font-weight:bold;display:none;}"
".banner-warn{background:rgba(234,179,8,0.12);border-color:var(--warn);color:#fef08a;}"
".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(165px,1fr));gap:8px;}"
".stat{background:rgba(15,23,42,0.65);padding:9px;border-radius:6px;border:1px solid var(--border);}"
".stat-label{font-size:0.74rem;color:var(--sub);margin-bottom:2px;}"
".stat-val{font-size:0.92rem;font-weight:bold;word-break:break-word;}"
".row{display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin-bottom:10px;}"
".btn{background:var(--primary);color:#000;font-weight:bold;border:none;padding:7px 13px;border-radius:6px;cursor:pointer;font-size:0.84rem;text-decoration:none;display:inline-block;}"
".btn-sm{padding:4px 9px;font-size:0.78rem;}"
".btn-sec{background:var(--border);color:#fff;}"
".btn-ok{background:var(--ok);color:#000;}"
".btn-warn{background:var(--warn);color:#000;}"
".btn-danger{background:var(--err);color:#fff;}"
".btn:disabled{opacity:0.45;cursor:not-allowed;}"
".dropzone{border:2px dashed var(--primary);border-radius:8px;padding:22px;text-align:center;cursor:pointer;background:rgba(56,189,248,0.05);margin-bottom:10px;}"
".pbar{width:100%;height:10px;background:var(--border);border-radius:5px;overflow:hidden;margin-top:8px;display:none;}"
".pfill{height:100%;background:var(--primary);width:0%;transition:width 0.2s;}"
".logbox{background:#020617;border:1px solid var(--border);border-radius:6px;padding:10px;font-family:monospace;font-size:0.78rem;height:320px;overflow-y:auto;white-space:pre-wrap;color:#7dd3fc;}"
".tbl-wrap{overflow-x:auto;border:1px solid var(--border);border-radius:6px;background:#020617;}"
"table{width:100%;border-collapse:collapse;font-size:0.8rem;}"
"th,td{padding:6px 8px;border-bottom:1px solid var(--border);text-align:left;vertical-align:top;}"
"th{color:var(--sub);background:rgba(30,41,59,0.9);position:sticky;top:0;}"
"td.mono{font-family:monospace;font-size:0.75rem;}"
".badge-ok{color:var(--ok);font-weight:bold;}.badge-err{color:var(--err);font-weight:bold;}.badge-warn{color:var(--warn);font-weight:bold;}"
".badge-def{color:var(--ok);font-size:0.72rem;font-weight:normal;margin-left:4px;}"
".badge-set{font-size:0.72rem;margin-left:6px;}"
".cfg-grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:10px;}"
".cfg-field{display:flex;flex-direction:column;gap:4px;}"
".cfg-field label{font-size:0.78rem;color:var(--sub);}"
".cfg-field input,.cfg-field select,select.ctrl{background:#020617;border:1px solid var(--border);color:var(--text);padding:6px 9px;border-radius:6px;font-size:0.86rem;}"
".cfg-field input:disabled{opacity:0.6;cursor:not-allowed;background:rgba(255,255,255,0.04);}"
".msg{margin-top:8px;font-size:0.85rem;font-weight:bold;}"
"</style></head><body>"

"<div class=\"header\"><h1>🛰 ESP32 GNSS Control</h1>"
"<div class=\"row\" style=\"margin:0;\">"
"<button class=\"btn btn-sec btn-sm\" onclick=\"act('/api/v1/gpx/rotate','Ротация GPX запрошена','dash_msg')\">📄 Ротация GPX</button>"
"<button class=\"btn btn-sec btn-sm\" onclick=\"act('/api/v1/ftp/sync','Синк FTP запущен','dash_msg')\">📤 Синк FTP</button>"
"<button class=\"btn btn-sec btn-sm\" onclick=\"buzz()\">🔔 Зуммер</button>"
"<button class=\"btn btn-danger btn-sm\" onclick=\"rb()\">🔄 Перезагрузить</button>"
"</div></div>"

"<div id=\"warn_banner\" class=\"banner\">⚠️ Ошибка оборудования (SD/GNSS). Запись остановлена — используйте интерфейс для диагностики и OTA.</div>"
"<div id=\"wardriving_banner\" class=\"banner banner-warn\">ℹ️ При подключении к домашней Wi-Fi AP сканирование Wardriving приостановлено. Запись GPX активна.</div>"
"<div id=\"dash_msg\" class=\"msg\"></div>"

"<div class=\"nav\">"
"<button class=\"active\" onclick=\"openTab('dash',this)\">Дашборд</button>"
"<button onclick=\"openTab('gnss',this)\">GNSS Монитор</button>"
"<button onclick=\"openTab('files',this)\">Файлы SD</button>"
"<button onclick=\"openTab('cfg',this)\">Конфигурация</button>"
"<button onclick=\"openTab('ota',this)\">OTA</button>"
"<button onclick=\"openTab('logs',this)\">Системный лог</button>"
"</div>"

"<div id=\"dash\" class=\"tab active\">"
"<div class=\"card\"><h3>📋 Чек-лист оборудования</h3><div class=\"grid\">"
"<div class=\"stat\"><div class=\"stat-label\">1. Конфигурация NVS</div><div class=\"stat-val\" id=\"chk_nvs\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">2. Wi-Fi AP</div><div class=\"stat-val\" id=\"chk_wifi\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">3. SD-карта</div><div class=\"stat-val\" id=\"chk_sd\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">4. GNSS модуль</div><div class=\"stat-val\" id=\"chk_gnss\">-</div></div>"
"</div></div>"
"<div class=\"card\"><h3>📊 Параметры системы</h3><div class=\"grid\">"
"<div class=\"stat\"><div class=\"stat-label\">Прошивка / ID</div><div class=\"stat-val\" id=\"fwv\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Сборка</div><div class=\"stat-val\" id=\"bld\" style=\"font-size:0.8rem;\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Heap (свободно / мин.)</div><div class=\"stat-val\" id=\"hp\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Время работы</div><div class=\"stat-val\" id=\"ut\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Причина сброса</div><div class=\"stat-val\" id=\"rr\" style=\"font-size:0.82rem;\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">GNSS Fix / Спутники</div><div class=\"stat-val\" id=\"fix\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Координаты</div><div class=\"stat-val\" id=\"pos\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">UART / Возраст PVT</div><div class=\"stat-val\" id=\"guart\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Wi-Fi (IP / RSSI)</div><div class=\"stat-val\" id=\"wstat\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">SD (свободно / всего)</div><div class=\"stat-val\" id=\"sdsp\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Очередь .rd (GPS / Wi-Fi)</div><div class=\"stat-val\" id=\"rdq\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">FTP (статус / последняя)</div><div class=\"stat-val\" id=\"ftps\">-</div></div>"
"</div></div></div>"

"<div id=\"gnss\" class=\"tab\">"
"<div class=\"card\"><h3>🛰 Онлайн-монитор UBX</h3>"
"<div class=\"row\">"
"<button class=\"btn btn-sm\" id=\"gm_toggle\" onclick=\"gmToggle()\">⏸ Пауза</button>"
"<select class=\"ctrl\" id=\"gm_dir\" onchange=\"gmChangeDir()\">"
"<option value=\"all\">Все (RX/TX)</option><option value=\"rx\">Только RX</option><option value=\"tx\">Только TX</option></select>"
"<button class=\"btn btn-sec btn-sm\" onclick=\"gmPollMsg('mon-ver')\">Опрос MON-VER</button>"
"<button class=\"btn btn-sec btn-sm\" onclick=\"gmPollMsg('nav-pvt')\">Опрос NAV-PVT</button>"
"<button class=\"btn btn-danger btn-sm\" onclick=\"gmClear()\">Очистить</button>"
"<span id=\"gm_st\" style=\"font-size:0.8rem;color:var(--sub);\"></span>"
"</div>"
"<div class=\"grid\" style=\"margin-bottom:10px;\">"
"<div class=\"stat\"><div class=\"stat-label\">UART / Режим</div><div class=\"stat-val\" id=\"gm_uart\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Версия ПО (SW)</div><div class=\"stat-val\" id=\"gm_sw\" style=\"font-size:0.8rem;\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Версия АО (HW)</div><div class=\"stat-val\" id=\"gm_hw\" style=\"font-size:0.8rem;\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Байты RX / TX</div><div class=\"stat-val\" id=\"gm_bytes\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Пакеты RX / TX</div><div class=\"stat-val\" id=\"gm_frames\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">PVT / DOP / ACK / NAK / ERR</div><div class=\"stat-val\" id=\"gm_cnts\" style=\"font-size:0.82rem;\">-</div></div>"
"</div>"
"<div class=\"tbl-wrap\" style=\"max-height:360px;overflow-y:auto;\">"
"<table><thead><tr><th>Seq</th><th>мс</th><th>Напр.</th><th>Имя</th><th>Байт</th><th>Статус</th><th>Превью (HEX)</th></tr></thead>"
"<tbody id=\"gm_body\"></tbody></table></div>"
"<div id=\"gm_msg\" class=\"msg\"></div>"
"</div></div>"

"<div id=\"files\" class=\"tab\">"
"<div class=\"card\"><h3>📁 Файлы на SD-карте</h3>"
"<div class=\"row\">"
"<select class=\"ctrl\" id=\"f_dir\" onchange=\"fOffset=0;loadFiles()\">"
"<option value=\"gps.rd\">gps.rd (готовые GPX)</option>"
"<option value=\"gps.sd\">gps.sd (архив GPX)</option>"
"<option value=\"gps.wk\">gps.wk (активные GPX)</option>"
"<option value=\"wifi.rd\">wifi.rd (готовые CSV)</option>"
"<option value=\"wifi.sd\">wifi.sd (архив CSV)</option>"
"<option value=\"wifi.wk\">wifi.wk (активные CSV)</option></select>"
"<button class=\"btn btn-sm\" onclick=\"loadFiles()\">Обновить</button>"
"<span id=\"f_info\" style=\"font-size:0.82rem;color:var(--sub);\"></span>"
"</div>"
"<div class=\"tbl-wrap\"><table><thead><tr><th>Имя файла</th><th>Размер</th><th>Изменён (UTC)</th><th>Статус</th><th>Действия</th></tr></thead>"
"<tbody id=\"f_body\"></tbody></table></div>"
"<div class=\"row\" style=\"margin-top:10px;\">"
"<button class=\"btn btn-sec btn-sm\" id=\"f_prev\" onclick=\"fPage(-1)\">◀ Назад</button>"
"<button class=\"btn btn-sec btn-sm\" id=\"f_next\" onclick=\"fPage(1)\">Далее ▶</button>"
"</div>"
"<div id=\"f_msg\" class=\"msg\"></div>"
"</div></div>"

"<div id=\"cfg\" class=\"tab\"><div class=\"card\">"
"<h3>⚙️ Конфигурация устройства</h3>"
"<div id=\"cfg_reboot_warn\" class=\"banner banner-warn\">ℹ️ В файле /sdcard/config.json есть не применённые изменения. Перезагрузите устройство.</div>"
"<p style=\"font-size:0.82rem;color:var(--sub);margin-bottom:10px;\">"
"Поля SSID, FTP Addr, FTP User и Web User заблокированы. Пустые пароли не отправляются и не перезаписываются. Сохранение идёт в <code>/sdcard/config.json</code>."
"</p>"
"<h4>📶 Wi-Fi</h4><div class=\"cfg-grid\">"
"<div class=\"cfg-field\"><label>SSID (Read-Only)</label><input type=\"text\" id=\"c_ssid\" disabled></div>"
"<div class=\"cfg-field\"><label>Пароль Wi-Fi <span id=\"s_wifipasswd\" class=\"badge-set\"></span></label><input type=\"password\" id=\"c_wifipasswd\" maxlength=\"63\" placeholder=\"Оставьте пустым\" oninput=\"cp('wifipasswd')\"></div>"
"<div class=\"cfg-field\" id=\"w_wifipasswd_c\" style=\"display:none;\"><label style=\"color:var(--warn);\">Повторите пароль Wi-Fi</label><input type=\"password\" id=\"c_wifipasswd_c\" maxlength=\"63\"></div>"
"</div>"
"<h4>🌐 FTP</h4><div class=\"cfg-grid\">"
"<div class=\"cfg-field\"><label>FTP сервер (Read-Only)</label><input type=\"text\" id=\"c_ftpaddress\" disabled></div>"
"<div class=\"cfg-field\"><label>FTP пользователь (Read-Only)</label><input type=\"text\" id=\"c_ftpuser\" disabled></div>"
"<div class=\"cfg-field\"><label>FTP пароль <span id=\"s_ftppassword\" class=\"badge-set\"></span></label><input type=\"password\" id=\"c_ftppassword\" maxlength=\"31\" placeholder=\"Оставьте пустым\" oninput=\"cp('ftppassword')\"></div>"
"<div class=\"cfg-field\" id=\"w_ftppassword_c\" style=\"display:none;\"><label style=\"color:var(--warn);\">Повторите FTP пароль</label><input type=\"password\" id=\"c_ftppassword_c\" maxlength=\"31\"></div>"
"<div class=\"cfg-field\"><label>FTP порт (1..65535)<span id=\"def_ftpport\" class=\"badge-def\"></span></label><input type=\"number\" id=\"c_ftpport\" min=\"1\" max=\"65535\"></div>"
"<div class=\"cfg-field\"><label>Лимит CSV (байты)<span id=\"def_filesize\" class=\"badge-def\"></span></label><input type=\"number\" id=\"c_filesize\" min=\"1024\" max=\"104857600\"></div>"
"<div class=\"cfg-field\"><label>Отправка GPS<span id=\"def_gpssend\" class=\"badge-def\"></span></label><select id=\"c_gpssend\"><option value=\"true\">true</option><option value=\"false\">false</option></select></div>"
"<div class=\"cfg-field\"><label>Отправка Wi-Fi<span id=\"def_wifisend\" class=\"badge-def\"></span></label><select id=\"c_wifisend\"><option value=\"true\">true</option><option value=\"false\">false</option></select></div>"
"<div class=\"cfg-field\"><label>Звук FTP<span id=\"def_ftpbeep\" class=\"badge-def\"></span></label><select id=\"c_ftpbeep\"><option value=\"true\">true</option><option value=\"false\">false</option></select></div>"
"</div>"
"<h4>📡 GNSS и запись</h4><div class=\"cfg-grid\">"
"<div class=\"cfg-field\"><label>ID модуля (1..7)<span id=\"def_moduleid\" class=\"badge-def\"></span></label><input type=\"text\" id=\"c_moduleid\" maxlength=\"7\"></div>"
"<div class=\"cfg-field\"><label>PACC Mask (м)<span id=\"def_paccmask\" class=\"badge-def\"></span></label><input type=\"number\" id=\"c_paccmask\" min=\"0\" max=\"65535\"></div>"
"<div class=\"cfg-field\"><label>PDOP Mask<span id=\"def_pdopmask\" class=\"badge-def\"></span></label><input type=\"number\" id=\"c_pdopmask\" min=\"0\" max=\"65535\"></div>"
"<div class=\"cfg-field\"><label>Часовой пояс (UTC)<span id=\"def_timezone\" class=\"badge-def\"></span></label><input type=\"number\" id=\"c_timezone\" min=\"-12\" max=\"14\"></div>"
"<div class=\"cfg-field\"><label>Мин. размер .wk (байт)<span id=\"def_min_track_size\" class=\"badge-def\"></span></label><input type=\"number\" id=\"c_min_track_size\" min=\"1\" max=\"10485760\"></div>"
"</div>"
"<h4>🔒 Веб-сервер и API</h4><div class=\"cfg-grid\">"
"<div class=\"cfg-field\"><label>Включить веб-сервер<span id=\"def_webserverenable\" class=\"badge-def\"></span></label><select id=\"c_webserverenable\"><option value=\"true\">true</option><option value=\"false\">false</option></select></div>"
"<div class=\"cfg-field\"><label>Web User (Read-Only)</label><input type=\"text\" id=\"c_webuser\" disabled></div>"
"<div class=\"cfg-field\"><label>Web пароль <span id=\"s_webpassword\" class=\"badge-set\"></span></label><input type=\"password\" id=\"c_webpassword\" maxlength=\"63\" placeholder=\"Оставьте пустым\" oninput=\"cp('webpassword')\"></div>"
"<div class=\"cfg-field\" id=\"w_webpassword_c\" style=\"display:none;\"><label style=\"color:var(--warn);\">Повторите Web пароль</label><input type=\"password\" id=\"c_webpassword_c\" maxlength=\"63\"></div>"
"<div class=\"cfg-field\"><label>API Token (Bearer / X-API-Key) <span id=\"s_api_token\" class=\"badge-set\"></span></label><input type=\"password\" id=\"c_api_token\" maxlength=\"63\" placeholder=\"Новый токен (до 63)\"></div>"
"<div class=\"cfg-field\" style=\"justify-content:flex-end;\"><label><input type=\"checkbox\" id=\"c_clear_token\"> Очистить api_token (отключить токен)</label></div>"
"<div class=\"cfg-field\"><label>CORS Origin<span id=\"def_cors_origin\" class=\"badge-def\"></span></label><input type=\"text\" id=\"c_cors_origin\" maxlength=\"63\" placeholder=\"Пусто = выключен\"></div>"
"</div>"
"<div class=\"row\" style=\"margin-top:16px;\">"
"<button class=\"btn\" onclick=\"saveCfg()\">💾 Сохранить</button>"
"<button class=\"btn btn-warn\" onclick=\"resetCfg()\">↺ Сбросить к дефолтам</button>"
"<button class=\"btn btn-sec\" onclick=\"loadCfg()\">Обновить форму</button>"
"</div>"
"<div id=\"c_st\" class=\"msg\"></div>"
"</div></div>"

"<div id=\"ota\" class=\"tab\">"
"<div class=\"card\"><h3>📋 Состояние разделов OTA</h3><div class=\"grid\">"
"<div class=\"stat\"><div class=\"stat-label\">Активный раздел</div><div class=\"stat-val\" id=\"o_run\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Следующий раздел</div><div class=\"stat-val\" id=\"o_next\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Последнее OTA</div><div class=\"stat-val\" id=\"o_last\">-</div></div>"
"<div class=\"stat\"><div class=\"stat-label\">Откат Rollback</div><div class=\"stat-val\" id=\"o_rb\">-</div></div>"
"</div>"
"<div class=\"row\" style=\"margin-top:12px;\">"
"<button class=\"btn btn-ok btn-sm\" onclick=\"otaConfirm()\">✅ Подтвердить прошивку</button>"
"<button class=\"btn btn-danger btn-sm\" id=\"o_rb_btn\" onclick=\"otaRollback()\">↩ Откатить OTA</button>"
"</div><div id=\"o_msg\" class=\"msg\"></div></div>"
"<div class=\"card\"><h3>⬆️ Загрузка прошивки (.bin)</h3>"
"<div class=\"dropzone\" id=\"dz\" onclick=\"document.getElementById('fi').click()\">"
"<p>Выберите или перетащите файл <b>*.bin</b></p>"
"<span id=\"fn\" style=\"color:var(--sub);font-size:0.84rem;\">Файл не выбран</span>"
"<input type=\"file\" id=\"fi\" accept=\".bin\" style=\"display:none\" onchange=\"sf(this.files)\"></div>"
"<button class=\"btn\" id=\"ub\" disabled onclick=\"up()\">Прошить</button>"
"<div class=\"pbar\" id=\"pb\"><div class=\"pfill\" id=\"pf\"></div></div>"
"<div id=\"st\" class=\"msg\"></div>"
"</div></div>"

"<div id=\"logs\" class=\"tab\"><div class=\"card\">"
"<div class=\"row\" style=\"justify-content:space-between;\">"
"<h3 style=\"margin:0;\">Журнал работы</h3>"
"<div class=\"row\" style=\"margin:0;\">"
"<label style=\"font-size:0.82rem;\"><input type=\"checkbox\" id=\"sc\" checked> Автопрокрутка</label>"
"<button class=\"btn btn-sm\" onclick=\"loadLog()\">Обновить</button>"
"<button class=\"btn btn-sec btn-sm\" onclick=\"clearLog()\">Очистить</button>"
"<a class=\"btn btn-ok btn-sm\" href=\"/api/v1/logs/syslog\" onclick=\"setTimeout(loadLog,2500)\">📥 Скачать syslog</a>"
"</div></div>"
"<div id=\"log_sd_warn\" style=\"display:none;color:var(--warn);font-size:0.8rem;margin-bottom:8px;\">⚠️ SD-карта недоступна: журнал работает из DRAM-буфера.</div>"
"<div class=\"logbox\" id=\"lb\">Загрузка...</div>"
"</div></div>"

"<script>"
"let curTab='dash',file=null,cfgData=null,cfgDef=null,fOffset=0,fLimit=50;"
"let gmPaused=false,gmSeq=0,gmDir='all',gmRows=[],gmBusy=false;"
"function esc(s){return String(s==null?'':s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/\"/g,'&quot;');}"
"function fmtB(b){if(b==null)return'-';if(b>=1073741824)return(b/1073741824).toFixed(2)+' GB';if(b>=1048576)return(b/1048576).toFixed(1)+' MB';if(b>=1024)return(b/1024).toFixed(1)+' KB';return b+' B';}"
"function fmtUp(u){u=Math.floor(u||0);let h=Math.floor(u/3600),m=Math.floor((u%3600)/60),s=u%60;return(h>0?h+':':'')+(m<10&&h>0?'0'+m:m)+':'+(s<10?'0'+s:s);}"
"function msg(id,txt,ok){const el=document.getElementById(id);el.style.color=ok===true?'var(--ok)':(ok===false?'var(--err)':'var(--primary)');el.innerText=txt;}"
"async function apiErr(r){try{const j=await r.json();return(j&&j.error&&j.error.message)?j.error.message:('HTTP '+r.status);}catch(e){return'HTTP '+r.status;}}"
"function openTab(id,btn){curTab=id;document.querySelectorAll('.tab').forEach(x=>x.classList.remove('active'));document.querySelectorAll('.nav button').forEach(x=>x.classList.remove('active'));document.getElementById(id).classList.add('active');btn.classList.add('active');"
"if(id==='logs')loadLog();if(id==='cfg')loadCfg();if(id==='files')loadFiles();if(id==='ota')loadOta();if(id==='gnss')gmPoll();}"

"async function pollStatus(){try{const r=await fetch('/api/v1/status');if(!r.ok)return;const d=await r.json();"
"const c=d.checklist||{};"
"document.getElementById('chk_nvs').innerHTML=c.nvs_ok?'<span class=\"badge-ok\">🟢 ОК</span>':'<span class=\"badge-err\">🔴 Ошибка</span>';"
"document.getElementById('chk_wifi').innerHTML=c.wifi_ok?'<span class=\"badge-ok\">🟢 ОК</span>':'<span class=\"badge-warn\">🟡 Нет связи</span>';"
"document.getElementById('chk_sd').innerHTML=c.sd_ok?'<span class=\"badge-ok\">🟢 ОК</span>':'<span class=\"badge-err\">🔴 Ошибка</span>';"
"document.getElementById('chk_gnss').innerHTML=c.gnss_ok?'<span class=\"badge-ok\">🟢 ОК</span>':'<span class=\"badge-err\">🔴 Ошибка</span>';"
"document.getElementById('warn_banner').style.display=(!c.sd_ok||!c.gnss_ok)?'block':'none';"
"document.getElementById('log_sd_warn').style.display=!c.sd_ok?'block':'none';"
"document.getElementById('wardriving_banner').style.display='block';"
"document.getElementById('fwv').innerText=(d.fw_version||'-')+' / '+(d.module_id||'-');"
"document.getElementById('bld').innerText=d.build_date||'-';"
"document.getElementById('hp').innerText=fmtB(d.heap_free_bytes)+' / '+fmtB(d.heap_min_free_bytes);"
"document.getElementById('ut').innerText=fmtUp(d.uptime_sec);"
"document.getElementById('rr').innerText=d.reset_reason||'-';"
"const g=d.gnss||{};"
"document.getElementById('fix').innerText=(g.fix_valid?'3D FIX':'No Fix')+' / '+(g.num_sv||0)+' sat';"
"document.getElementById('pos').innerText=g.fix_valid?(Number(g.lat).toFixed(5)+', '+Number(g.lon).toFixed(5)):'-';"
"document.getElementById('guart').innerText=(g.baudrate||0)+' / '+(g.last_pvt_age_ms!=null?(g.last_pvt_age_ms+' мс'):'-');"
"const w=d.wifi||{};"
"document.getElementById('wstat').innerText=w.connected?((w.ip||'-')+' ('+w.rssi_dbm+' dBm)'):'Отключён';"
"const s=d.storage||{};"
"document.getElementById('sdsp').innerText=s.mounted?(fmtB(s.free_bytes)+' / '+fmtB(s.total_bytes)):'Не смонтирована';"
"document.getElementById('rdq').innerText=s.mounted?((s.gps_rd_count||0)+' / '+(s.wifi_rd_count||0)):'-';"
"const f=d.ftp||{};"
"document.getElementById('ftps').innerText=(f.busy?'Отправка':'Ожидание')+' (ok:'+(f.last_uploaded_count||0)+', err:'+(f.last_failed_count||0)+')';"
"}catch(e){console.error(e);}}"
"setInterval(pollStatus,3000);pollStatus();"

"async function act(url,okTxt,msgId){msg(msgId,'Выполнение...',null);try{const r=await fetch(url,{method:'POST'});if(r.ok)msg(msgId,'✅ '+okTxt,true);else msg(msgId,'❌ '+await apiErr(r),false);}catch(e){msg(msgId,'❌ '+e.message,false);}}"
"async function buzz(){msg('dash_msg','Сигнал...',null);const r=await fetch('/api/v1/system/buzzer',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({sound:'file_rotate'})});msg('dash_msg',r.ok?'✅ Зуммер запущен':('❌ '+await apiErr(r)),r.ok);}"
"function rb(){if(!confirm('Перезагрузить ESP32?'))return;fetch('/api/v1/system/reboot',{method:'POST'}).then(r=>{if(r.ok){alert('ESP32 перезагружается...');setTimeout(()=>location.reload(),5000);}});}"

"function gmToggle(){gmPaused=!gmPaused;document.getElementById('gm_toggle').innerText=gmPaused?'▶ Старт':'⏸ Пауза';if(!gmPaused&&curTab==='gnss')gmPoll();}"
"function gmChangeDir(){gmDir=document.getElementById('gm_dir').value;gmSeq=0;gmRows=[];renderGm();gmPoll();}"
"async function gmClear(){const r=await fetch('/api/v1/gnss/monitor',{method:'DELETE'});if(r.ok){gmRows=[];renderGm();msg('gm_msg','✅ Буфер монитора очищен',true);}else msg('gm_msg','❌ '+await apiErr(r),false);}"
"async function gmPollMsg(m){const r=await fetch('/api/v1/gnss/poll',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({message:m})});msg('gm_msg',r.ok?('✅ Запрос '+m+' отправлен'):('❌ '+await apiErr(r)),r.ok);if(r.ok)setTimeout(gmPoll,250);}"
"function renderGm(){const tb=document.getElementById('gm_body');tb.innerHTML=gmRows.slice().reverse().map(x=>'<tr><td class=\"mono\">'+x.seq+'</td><td class=\"mono\">'+x.uptime_ms+'</td><td>'+(x.dir==='tx'?'<span class=\"badge-warn\">TX</span>':'<span class=\"badge-ok\">RX</span>')+'</td><td class=\"mono\">'+esc(x.name)+'</td><td class=\"mono\">'+x.payload_len+'</td><td>'+esc(x.status)+'</td><td class=\"mono\">'+esc(x.preview_hex)+'</td></tr>').join('');}"
"async function gmPoll(){if(curTab!=='gnss'||gmPaused||gmBusy)return;gmBusy=true;try{const r=await fetch('/api/v1/gnss/monitor?since_seq='+gmSeq+'&limit=32&dir='+encodeURIComponent(gmDir));if(!r.ok){document.getElementById('gm_st').innerText=await apiErr(r);return;}const d=await r.json();"
"if(gmSeq>0&&d.dropped_before_seq>gmSeq){gmRows=[];document.getElementById('gm_st').innerText='Пропуск кадров до #'+d.dropped_before_seq;}else{document.getElementById('gm_st').innerText='seq: '+(d.latest_seq||0);}"
"if(d.frames&&d.frames.length){gmRows=gmRows.concat(d.frames);if(gmRows.length>64)gmRows=gmRows.slice(gmRows.length-64);renderGm();}"
"if(d.latest_seq!=null&&d.latest_seq>gmSeq)gmSeq=d.latest_seq;"
"document.getElementById('gm_uart').innerText=(d.baudrate||0)+' / '+(d.ubx_mode?'UBX':'auto');"
"const mv=d.mon_ver||{};document.getElementById('gm_sw').innerText=mv.available?(mv.sw_version||'-'):'-';document.getElementById('gm_hw').innerText=mv.available?(mv.hw_version||'-'):'-';"
"const s=d.stats||{};document.getElementById('gm_bytes').innerText=(s.rx_bytes_total||0)+' / '+(s.tx_bytes_total||0);"
"document.getElementById('gm_frames').innerText=(s.rx_frames_total||0)+' / '+(s.tx_frames_total||0);"
"document.getElementById('gm_cnts').innerText=(s.pvt_cnt||0)+' / '+(s.dop_cnt||0)+' / '+(s.ack_cnt||0)+' / '+(s.nak_cnt||0)+' / '+(s.err_cnt||0);"
"}catch(e){console.error(e);}finally{gmBusy=false;}}"
"setInterval(()=>{if(curTab==='gnss'&&!gmPaused)gmPoll();},1000);"

"function fPage(dir){fOffset=Math.max(0,fOffset+dir*fLimit);loadFiles();}"
"async function delFile(dir,name){if(!confirm('Удалить '+dir+'/'+name+'?'))return;const r=await fetch('/api/v1/files/'+encodeURIComponent(dir)+'/'+encodeURIComponent(name),{method:'DELETE'});if(r.ok){msg('f_msg','✅ Удалено',true);loadFiles();}else msg('f_msg','❌ '+await apiErr(r),false);}"
"async function loadFiles(){const dir=document.getElementById('f_dir').value;const isWk=dir.endsWith('.wk');document.getElementById('f_body').innerHTML='<tr><td colspan=\"5\">Загрузка...</td></tr>';"
"try{const r=await fetch('/api/v1/files?dir='+encodeURIComponent(dir)+'&limit='+fLimit+'&offset='+fOffset);if(!r.ok){document.getElementById('f_body').innerHTML='';msg('f_msg','❌ '+await apiErr(r),false);return;}"
"const d=await r.json();document.getElementById('f_info').innerText='Всего: '+d.total+' | Показано: '+(d.files.length?(d.offset+1)+'–'+(d.offset+d.files.length):'0');"
"document.getElementById('f_prev').disabled=d.offset<=0;document.getElementById('f_next').disabled=!d.has_more;msg('f_msg','',null);"
"document.getElementById('f_body').innerHTML=d.files.length?d.files.map(f=>{const st=f.active?'<span class=\"badge-warn\">active</span>':(isWk?'wk':'ready');const dlUrl='/api/v1/files/'+encodeURIComponent(dir)+'/'+encodeURIComponent(f.name);"
"const acts=isWk?'<span style=\"color:var(--sub);\">Только просмотр</span>':'<a class=\"btn btn-sm btn-ok\" href=\"'+dlUrl+'\">Скачать</a> <button class=\"btn btn-sm btn-danger\" data-dir=\"'+esc(dir)+'\" data-name=\"'+esc(f.name)+'\" onclick=\"delFile(this.dataset.dir,this.dataset.name)\">Удалить</button>';"
"return'<tr><td class=\"mono\">'+esc(f.name)+'</td><td>'+fmtB(f.size_bytes)+'</td><td class=\"mono\">'+esc(f.mtime_utc||'-')+'</td><td>'+st+'</td><td>'+acts+'</td></tr>';}).join(''):'<tr><td colspan=\"5\">Каталог пуст</td></tr>';"
"}catch(e){msg('f_msg','❌ '+e.message,false);}}"

"function cp(id){const v=document.getElementById('c_'+id).value;document.getElementById('w_'+id+'_c').style.display=v.length>0?'flex':'none';}"
"function setDef(k,v,d){const el=document.getElementById('def_'+k);if(el)el.innerText=(String(v)===String(d))?' [По умолчанию]':'';}"
"function setFlag(k,on){const el=document.getElementById('s_'+k);if(el)el.innerHTML=on?'<span class=\"badge-ok\">[Установлен]</span>':'<span style=\"color:var(--sub);\">[Не задан]</span>';}"
"async function loadCfg(){try{const r=await fetch('/api/v1/config');if(!r.ok){msg('c_st','❌ '+await apiErr(r),false);return;}const res=await r.json();"
"cfgData=res.saved||res.active;cfgDef=res.defaults;const c=cfgData,d=cfgDef;"
"document.getElementById('cfg_reboot_warn').style.display=res.reboot_required?'block':'none';"
"document.getElementById('c_ssid').value=c.ssid||'';"
"document.getElementById('c_ftpaddress').value=c.ftpaddress||'';"
"document.getElementById('c_ftpuser').value=c.ftpuser||'';"
"document.getElementById('c_webuser').value=c.webuser||'';"
"['wifipasswd','ftppassword','webpassword'].forEach(k=>{document.getElementById('c_'+k).value='';document.getElementById('c_'+k+'_c').value='';document.getElementById('w_'+k+'_c').style.display='none';});"
"document.getElementById('c_api_token').value='';document.getElementById('c_clear_token').checked=false;"
"setFlag('wifipasswd',c.wifipasswd_set);setFlag('ftppassword',c.ftppassword_set);setFlag('webpassword',c.webpassword_set);setFlag('api_token',c.api_token_set);"
"document.getElementById('c_ftpport').value=c.ftpport;document.getElementById('c_filesize').value=c.filesize;"
"document.getElementById('c_gpssend').value=c.gpssend?'true':'false';document.getElementById('c_wifisend').value=c.wifisend?'true':'false';document.getElementById('c_ftpbeep').value=c.ftpbeep?'true':'false';"
"document.getElementById('c_moduleid').value=c.moduleid||'';document.getElementById('c_paccmask').value=c.paccmask;document.getElementById('c_pdopmask').value=c.pdopmask;"
"document.getElementById('c_timezone').value=c.timezone;document.getElementById('c_min_track_size').value=c.min_track_size;"
"document.getElementById('c_webserverenable').value=c.webserverenable?'true':'false';document.getElementById('c_cors_origin').value=c.cors_origin||'';"
"['ftpport','filesize','gpssend','wifisend','ftpbeep','moduleid','paccmask','pdopmask','timezone','min_track_size','webserverenable','cors_origin'].forEach(k=>setDef(k,c[k],d[k]));"
"msg('c_st','',null);}catch(e){msg('c_st','❌ '+e.message,false);}}"

"async function saveCfg(){if(!cfgData)return;"
"const wp=document.getElementById('c_wifipasswd').value,wpc=document.getElementById('c_wifipasswd_c').value;"
"if(wp&&wp!==wpc){msg('c_st','❌ Пароли Wi-Fi не совпадают',false);return;}"
"const fp=document.getElementById('c_ftppassword').value,fpc=document.getElementById('c_ftppassword_c').value;"
"if(fp&&fp!==fpc){msg('c_st','❌ FTP пароли не совпадают',false);return;}"
"const wbp=document.getElementById('c_webpassword').value,wbpc=document.getElementById('c_webpassword_c').value;"
"if(wbp&&wbp!==wbpc){msg('c_st','❌ Web пароли не совпадают',false);return;}"
"const body={"
"ftpport:parseInt(document.getElementById('c_ftpport').value,10),"
"filesize:parseInt(document.getElementById('c_filesize').value,10),"
"gpssend:document.getElementById('c_gpssend').value==='true',"
"wifisend:document.getElementById('c_wifisend').value==='true',"
"ftpbeep:document.getElementById('c_ftpbeep').value==='true',"
"moduleid:document.getElementById('c_moduleid').value,"
"paccmask:parseInt(document.getElementById('c_paccmask').value,10),"
"pdopmask:parseInt(document.getElementById('c_pdopmask').value,10),"
"timezone:parseInt(document.getElementById('c_timezone').value,10),"
"min_track_size:parseInt(document.getElementById('c_min_track_size').value,10),"
"webserverenable:document.getElementById('c_webserverenable').value==='true',"
"cors_origin:document.getElementById('c_cors_origin').value};"
"if(wp.length>0)body.wifipasswd=wp;if(fp.length>0)body.ftppassword=fp;if(wbp.length>0)body.webpassword=wbp;"
"const tok=document.getElementById('c_api_token').value,clrTok=document.getElementById('c_clear_token').checked;"
"if(clrTok)body.api_token='';else if(tok.length>0)body.api_token=tok;"
"msg('c_st','Сохранение...',null);"
"const r=await fetch('/api/v1/config',{method:'PATCH',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});"
"if(r.ok){const res=await r.json();msg('c_st','✅ '+(res.message||'Сохранено'),true);setTimeout(loadCfg,1000);}else msg('c_st','❌ '+await apiErr(r),false);}"

"async function resetCfg(){if(!confirm('Сбросить параметры к значениям по умолчанию (параметры доступа и подключения сохранятся)?'))return;"
"const r=await fetch('/api/v1/config/reset',{method:'POST'});if(r.ok){const res=await r.json();msg('c_st','✅ '+(res.message||'Сброшено'),true);setTimeout(loadCfg,800);}else msg('c_st','❌ '+await apiErr(r),false);}"

"async function loadOta(){try{const r=await fetch('/api/v1/ota');if(!r.ok)return;const d=await r.json();"
"const rn=d.running||{};document.getElementById('o_run').innerText=(rn.label||'-')+' ('+(rn.ota_state||'-')+') '+(rn.version||'');"
"const nx=d.next;document.getElementById('o_next').innerText=nx?((nx.label||'-')+' ('+fmtB(nx.size)+') '+(nx.version||'')):'-';"
"const lu=d.last_update||{};const sm={sd:'SD-карта',web:'Веб',none:'Нет'};"
"let ls=sm[lu.source]||lu.source||'Нет';if(lu.source&&lu.source!=='none')ls+=lu.download_ok?(d.pending_verify?' (ждёт подтверждения)':(lu.first_boot_ok?' (OK)':' (ошибка старта)')):(' (сбой: '+(lu.error_msg||'')+')');"
"document.getElementById('o_last').innerText=ls;"
"document.getElementById('o_rb').innerHTML=d.rollback_possible?'<span class=\"badge-ok\">Доступен</span>':'<span style=\"color:var(--sub);\">Недоступен</span>';"
"document.getElementById('o_rb_btn').disabled=!d.rollback_possible;}catch(e){console.error(e);}}"
"async function otaConfirm(){const r=await fetch('/api/v1/ota/confirm',{method:'POST'});msg('o_msg',r.ok?'✅ Прошивка подтверждена':('❌ '+await apiErr(r)),r.ok);loadOta();}"
"async function otaRollback(){if(!confirm('Откатить прошивку на предыдущий раздел OTA и перезагрузиться?'))return;const r=await fetch('/api/v1/ota/rollback',{method:'POST'});msg('o_msg',r.ok?'✅ Запланирован откат и перезагрузка...':('❌ '+await apiErr(r)),r.ok);}"
"function sf(fl){if(!fl.length)return;const f=fl[0];if(!f.name.toLowerCase().endsWith('.bin')){alert('Выберите файл .bin');return;}file=f;document.getElementById('fn').innerText=f.name+' ('+fmtB(f.size)+')';document.getElementById('ub').disabled=false;}"
"const dz=document.getElementById('dz');dz.ondragover=dz.ondragenter=(e)=>{e.preventDefault();};dz.ondrop=(e)=>{e.preventDefault();sf(e.dataTransfer.files);};"
"function up(){if(!file)return;const btn=document.getElementById('ub'),bar=document.getElementById('pb'),fill=document.getElementById('pf');"
"btn.disabled=true;bar.style.display='block';msg('st','Передача...',null);"
"const x=new XMLHttpRequest();x.open('POST','/api/v1/ota/upload',true);"
"x.upload.onprogress=(e)=>{if(e.lengthComputable){const p=(e.loaded/e.total*100).toFixed(0);fill.style.width=p+'%';msg('st','Загрузка: '+p+'%',null);}};"
"x.onload=()=>{if(x.status===200||x.status===202){msg('st','✅ Прошивка загружена! Перезагрузка через 3 сек...',true);}else{let t=x.responseText;try{t=JSON.parse(t).error.message||t;}catch(e){}msg('st','❌ Ошибка: '+t,false);btn.disabled=false;}};"
"x.onerror=()=>{msg('st','❌ Ошибка сети',false);btn.disabled=false;};x.send(file);}"

"async function loadLog(){const r=await fetch('/api/v1/logs/live');if(!r.ok)return;const t=await r.text();const box=document.getElementById('lb');box.innerText=t||'Лог пуст';if(document.getElementById('sc').checked)box.scrollTop=box.scrollHeight;}"
"async function clearLog(){const r=await fetch('/api/v1/logs/live',{method:'DELETE'});if(r.ok)loadLog();}"
"</script></body></html>";

// ====================================================================================
// Обработчик GET / (главная страница)
// ====================================================================================
static esp_err_t root_get_handler(httpd_req_t *req)
{
    if (!app_api_check_auth(req)) {
        return app_api_send_401(req);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// ====================================================================================
// Управление сервером
// ====================================================================================
bool app_webserver_is_enabled_in_config(void)
{
    return g_app_config.webserver_enable && app_api_is_auth_configured();
}

esp_err_t app_webserver_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    if (!app_webserver_is_enabled_in_config()) {
        ESP_LOGI(TAG, "Webserver activation conditions not met in config.");
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.ctrl_port = 32768;
    config.max_uri_handlers = 12;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;
    config.stack_size = 8192;

    ESP_LOGI(TAG, "Starting Webserver on port %d...", config.server_port);
    if (httpd_start(&s_server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP Webserver!");
        return ESP_FAIL;
    }

    const httpd_uri_t root_uri = {
        .uri      = "/",
        .method   = HTTP_GET,
        .handler  = root_get_handler,
        .user_ctx = NULL
    };

    if (httpd_register_uri_handler(s_server, &root_uri) != ESP_OK ||
        app_api_register_handlers(s_server) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register HTTP URI handlers!");
        httpd_stop(s_server);
        s_server = NULL;
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Webserver successfully started (REST API v1 enabled)!");
    return ESP_OK;
}

void app_webserver_stop(void)
{
    if (s_server != NULL) {
        ESP_LOGI(TAG, "Stopping Webserver...");
        httpd_stop(s_server);
        s_server = NULL;
    }
}

bool app_webserver_is_running(void)
{
    return (s_server != NULL);
}

static void webserver_monitor_task(void *pvParameters)
{
    for (;;) {
        /* Ожидаем подключения к Wi-Fi */
        EventBits_t bits = xEventGroupWaitBits(g_network_event_group, BIT_WIFI_CONNECTED,
                                               pdFALSE, pdFALSE, portMAX_DELAY);

        if (bits & BIT_WIFI_CONNECTED) {
            g_system_checklist.wifi_ok = true;
            if (app_webserver_is_enabled_in_config() && !app_webserver_is_running()) {
                ESP_LOGI(TAG, "WiFi connected. Starting Webserver...");
                app_webserver_start();
            }

            /* Ждём, пока подключение активно */
            while (xEventGroupGetBits(g_network_event_group) & BIT_WIFI_CONNECTED) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }

            g_system_checklist.wifi_ok = false;
            if (app_webserver_is_running()) {
                ESP_LOGI(TAG, "WiFi disconnected. Stopping Webserver...");
                app_webserver_stop();
            }
        }
    }
}

void app_webserver_init(void)
{
    if (app_api_init() != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize REST API v1 primitives");
    }
    xTaskCreate(webserver_monitor_task, "webserver_monitor", 4096, NULL, 4, NULL);
}
