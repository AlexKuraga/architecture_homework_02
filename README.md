# File Storage API на C++ / Poco

## Лабораторная работа №2

Учебный REST API сервис для варианта 11: хранение файлов, папок и пользователей. Сервис реализован на C++17 с использованием Poco `HTTPServer`, `HTTPRequestHandlerFactory`, `Poco::JSON` и in-memory хранилища.

## Реализованные требования

| Требование | Реализация |
|---|---|
| Создание нового пользователя | `POST /users` |
| Поиск пользователя по логину | `GET /users?login=alice` |
| Поиск пользователя по маске имени и фамилии | `GET /users?firstNameMask=Ali*&lastNameMask=Iva*` |
| Создание новой папки | `POST /folders` |
| Получение списка всех папок | `GET /folders` — папки текущего пользователя |
| Создание файла в папке | `POST /folders/{folderId}/files` |
| Получение файла по имени | `GET /folders/{folderId}/files/{fileName}` и дополнительно `GET /files?name=...` |
| Удаление файла | `DELETE /folders/{folderId}/files/{fileName}` |
| Удаление папки | `DELETE /folders/{folderId}` |
| Аутентификация | session-based bearer token через `POST /auth/login` |
| Защищенные endpoints | все endpoints, кроме `POST /users`, `POST /auth/login`, `GET /` |
| OpenAPI | `openapi.yaml` |
| Docker | `Dockerfile`, `docker-compose.yaml` |
| Тесты | `tests/smoke.sh` |

## Архитектура

Проект намеренно компактный: вся логика находится в `src/main.cpp`, но код разделен на логические классы и DTO-функции:

- `InMemoryStore` — потокобезопасное in-memory хранилище пользователей, папок, файлов и сессий.
- `ApiHandlerFactory` — фабрика обработчиков Poco.
- `ApiHandler` — маршрутизация по HTTP method + URI path.
- DTO-функции `userToDto`, `folderToDto`, `fileToDto` — сериализация доменных объектов в JSON.
- `requireAuth` — middleware-подобная проверка `Authorization: Bearer <token>`.

`Poco::Net::HTTPServer` обрабатывает запросы многопоточно, поэтому доступ к общему состоянию защищен `std::mutex`.

## Модель данных

### User

```json
{
  "id": "uuid",
  "login": "alice",
  "firstName": "Alice",
  "lastName": "Ivanova",
  "createdAt": "2026-05-03T10:00:00Z"
}
```

Пароль наружу не возвращается. В памяти хранится `salt + sha256(password + salt)`. Для production следует использовать Argon2id или bcrypt, но для учебного проекта без внешних зависимостей это достаточная демонстрация отсутствия хранения plaintext-пароля.

### Folder

```json
{
  "id": "uuid",
  "name": "docs",
  "parentFolderId": null,
  "ownerUserId": "uuid",
  "createdAt": "2026-05-03T10:00:00Z"
}
```

### File

```json
{
  "id": "uuid",
  "folderId": "uuid",
  "name": "report.txt",
  "mediaType": "text/plain",
  "sizeBytes": 5,
  "contentBase64": "SGVsbG8=",
  "createdAt": "2026-05-03T10:00:00Z"
}
```

Содержимое файла передается как `contentBase64`. Это упрощает JSON DTO, OpenAPI и curl-тесты. Для production-версии лучше использовать multipart upload или объектное хранилище.

## HTTP статус-коды

| Код | Сценарий |
|---|---|
| `200 OK` | успешное чтение, поиск, логин |
| `201 Created` | создание пользователя, папки или файла |
| `204 No Content` | успешное удаление |
| `400 Bad Request` | некорректный query string или malformed JSON |
| `401 Unauthorized` | отсутствует или неверен bearer token |
| `404 Not Found` | ресурс не найден или недоступен текущему пользователю |
| `409 Conflict` | дубликат login/folder/file или попытка удалить непустую папку |
| `415 Unsupported Media Type` | тело запроса не `application/json` |
| `422 Unprocessable Entity` | JSON корректный, но нарушены доменные ограничения |

## Запуск через Docker Compose

```bash
docker compose up --build
```

После запуска:

- API: <http://localhost:8080>
- Swagger UI: <http://localhost:8081>

## Локальная сборка без Docker

Зависимости:

- C++17 compiler
- CMake >= 3.16
- Poco development libraries: Foundation, Util, Net, JSON

Ubuntu/Debian:

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake libpoco-dev
cmake -S . -B build
cmake --build build -j
PORT=8080 ./build/file_storage_api
```

## Примеры curl

### 1. Создать пользователя

```bash
curl -i -X POST http://localhost:8080/users \
  -H 'Content-Type: application/json' \
  -d '{"login":"alice","password":"S3cret123","firstName":"Alice","lastName":"Ivanova"}'
```

Ожидаемый статус: `201 Created`.

### 2. Получить bearer token

```bash
TOKEN=$(curl -s -X POST http://localhost:8080/auth/login \
  -H 'Content-Type: application/json' \
  -d '{"login":"alice","password":"S3cret123"}' | jq -r .accessToken)
```

Ожидаемый статус: `200 OK`.

### 3. Найти пользователя по логину

```bash
curl -i "http://localhost:8080/users?login=alice" \
  -H "Authorization: Bearer $TOKEN"
```

### 4. Найти пользователя по маске имени и фамилии

```bash
curl -i "http://localhost:8080/users?firstNameMask=Ali*&lastNameMask=Iva*" \
  -H "Authorization: Bearer $TOKEN"
```

### 5. Создать папку

```bash
FOLDER_ID=$(curl -s -X POST http://localhost:8080/folders \
  -H "Authorization: Bearer $TOKEN" \
  -H 'Content-Type: application/json' \
  -d '{"name":"docs","parentFolderId":null}' | jq -r .id)
```

### 6. Получить список папок

```bash
curl -i http://localhost:8080/folders \
  -H "Authorization: Bearer $TOKEN"
```

### 7. Создать файл в папке

```bash
curl -i -X POST "http://localhost:8080/folders/$FOLDER_ID/files" \
  -H "Authorization: Bearer $TOKEN" \
  -H 'Content-Type: application/json' \
  -d '{"name":"report.txt","mediaType":"text/plain","contentBase64":"SGVsbG8="}'
```

### 8. Получить файл по имени в папке

```bash
curl -i "http://localhost:8080/folders/$FOLDER_ID/files/report.txt" \
  -H "Authorization: Bearer $TOKEN"
```

### 9. Найти файл только по имени

```bash
curl -i "http://localhost:8080/files?name=report.txt" \
  -H "Authorization: Bearer $TOKEN"
```

### 10. Удалить файл

```bash
curl -i -X DELETE "http://localhost:8080/folders/$FOLDER_ID/files/report.txt" \
  -H "Authorization: Bearer $TOKEN"
```

Ожидаемый статус: `204 No Content`.

### 11. Удалить папку

```bash
curl -i -X DELETE "http://localhost:8080/folders/$FOLDER_ID" \
  -H "Authorization: Bearer $TOKEN"
```

Ожидаемый статус: `204 No Content`.

## Негативные сценарии

```bash
# Нет токена: 401
curl -i http://localhost:8080/folders

# Дублирующийся login: 409
curl -i -X POST http://localhost:8080/users \
  -H 'Content-Type: application/json' \
  -d '{"login":"alice","password":"S3cret123","firstName":"Alice","lastName":"Ivanova"}'

# Неверный Content-Type: 415
curl -i -X POST http://localhost:8080/users \
  -H 'Content-Type: text/plain' \
  -d 'not-json'

# Невалидный base64: 422
curl -i -X POST "http://localhost:8080/folders/$FOLDER_ID/files" \
  -H "Authorization: Bearer $TOKEN" \
  -H 'Content-Type: application/json' \
  -d '{"name":"bad.txt","mediaType":"text/plain","contentBase64":"%%%"}'
```

## Автоматический smoke-тест

После запуска сервиса:

```bash
./tests/smoke.sh
```

Скрипт проверяет успешный сценарий и несколько ошибок: отсутствие токена, дубликат пользователя, неверный base64, удаление непустой папки.

## Упрощения учебной реализации

1. Данные хранятся in-memory и теряются после рестарта.
2. Bearer token является session-token, а не JWT. Это допустимо по заданию, так как разрешена session-based authentication.
3. Пароль хешируется через salted SHA-256 только для учебной демонстрации. Для production требуется password KDF.
4. Файлы передаются через JSON `contentBase64`, а не через multipart upload.
5. Удаление непустой папки возвращает `409 Conflict`; каскадное удаление намеренно не выполняется.
