#include "WebServer.h"
#include "MathParser.h"
#include <QPointF>
#include <QTcpServer>
#include <QTcpSocket>
#include <QSqlQuery>
#include <QSqlError>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QFile>
#include <QRandomGenerator>
#include <QDebug>
#include <cmath>
#include <QUrl>
#include <QCryptographicHash>
#include <QTextStream>

WebServer::WebServer(QObject *parent)
    : QObject(parent), server(new QTcpServer(this))
{
    connect(server, &QTcpServer::newConnection, this, &WebServer::handleNewConnection);
}

WebServer::~WebServer()
{
    stopServer();
}

QString WebServer::errorString() const
{
    return server->errorString();
}

void WebServer::setDatabase(const QSqlDatabase &database)
{
    this->db = database;
}

bool WebServer::startServer(quint16 port)
{

    if (!db.isOpen()) {
        qCritical() << "База данных не подключена!";
        return false;
    }

    if (!server->listen(QHostAddress::AnyIPv4, port)) {
        if (!server->listen(QHostAddress::AnyIPv6, port)) {
            if (!server->listen(QHostAddress::Any, port)) {
                qCritical() << "Не удалось запустить сервер на порту" << port << ":" << server->errorString();
                return false;
            }
        }
    }

    qDebug() << "Сервер запущен на порту" << port;
    return true;
}

void WebServer::stopServer()
{
    QList<QTcpSocket*> sockets = clientSessions.keys();

    for (auto socket : sockets) {
        socket->close();
        socket->deleteLater();
    }

    clientSessions.clear();

    server->close();

    qDebug() << "Сервер остановлен";
}

void WebServer::handleNewConnection()
{
    while (server->hasPendingConnections()) {
        QTcpSocket *client = server->nextPendingConnection();
        connect(client, &QTcpSocket::readyRead, this, &WebServer::readClientData);
        connect(client, &QTcpSocket::disconnected, this, &WebServer::clientDisconnected);

        QString clientInfo = QString("%1:%2").arg(client->peerAddress().toString()).arg(client->peerPort());
        qDebug() << "Новое подключение:" << client->peerAddress().toString();
    }
}

void WebServer::clientDisconnected()
{
    QTcpSocket *client = qobject_cast<QTcpSocket*>(sender());
    if (client) {
        QString clientInfo = QString("%1:%2").arg(client->peerAddress().toString()).arg(client->peerPort());
        clientSessions.remove(client);
        client->deleteLater();

        qDebug() << "Клиент отключён";
    }
}

void WebServer::readClientData()
{
    QTcpSocket *client = qobject_cast<QTcpSocket*>(sender());
    if (!client) return;

    QByteArray &buffer = requestBuffers[client];
    buffer.append(client->readAll());

    if (!buffer.contains("\r\n\r\n")) {
        return;
    }

    int headerEnd = buffer.indexOf("\r\n\r\n");
    QByteArray header = buffer.left(headerEnd);
    QStringList lines = QString::fromUtf8(header).split("\r\n");

    if (lines.isEmpty()) return;

    int contentLength = -1;
    for (const QString &line : lines) {
        if (line.startsWith("Content-Length:", Qt::CaseInsensitive)) {
            contentLength = line.mid(15).trimmed().toInt();
            break;
        }
    }

    int expectedTotal = headerEnd + 4 + contentLength;
    if (buffer.size() < expectedTotal) {
        return;
    }

    QString request = QString::fromUtf8(buffer);

    QString response = handleRequest(request, client);
    client->write(response.toUtf8());
    client->disconnectFromHost();

    requestBuffers.remove(client);
}

QString WebServer::handleRequest(const QString &rawRequest, QTcpSocket *client)
{
    if (rawRequest.isEmpty()) {
        return "HTTP/1.1 400 Bad Request\r\n\r\n";
    }

    QStringList lines = rawRequest.split("\r\n");
    if (lines.isEmpty()) {
        return "HTTP/1.1 400 Bad Request\r\n\r\n";
    }

    QString firstLine = lines[0];
    QStringList parts = firstLine.split(" ");
    if (parts.size() < 2) {
        return "HTTP/1.1 400 Bad Request\r\n\r\n";
    }

    QString method = parts[0];
    QString path = parts[1];

    qDebug() << "HTTP" << method << path;

    QString body;
    bool inBody = false;
    for (int i = 1; i < lines.size(); i++) {
        if (lines[i].isEmpty()) {
            inBody = true;
            continue;
        }
        if (inBody) {
            body += lines[i];
        }
    }

    if (path.startsWith("/api/")) {
        QString apiPath = path.mid(5); // Убираем "/api/"
        return handleApiRequest(method, apiPath, body, client);
    }

    if (path == "/" || path == "/index.html" || path.isEmpty()) {
        return serveStaticFile(":/index.html", "text/html");
    }
    else if (path == "/styles.css") {
        return serveStaticFile(":/styles.css", "text/css");
    }
    else if (path == "/script.js") {
        return serveStaticFile(":/script.js", "application/javascript");
    }
    return "HTTP/1.1 404 Not Found\r\n\r\n";
}

QString WebServer::serveStaticFile(const QString &resourcePath, const QString &contentType)
{
    QFile file(resourcePath);
    if (file.exists() && file.open(QIODevice::ReadOnly)) {
        QByteArray content = file.readAll();
        file.close();

        return QString("HTTP/1.1 200 OK\r\n"
                       "Content-Type: %1; charset=utf-8\r\n"
                       "Content-Length: %2\r\n"
                       "Connection: close\r\n"
                       "\r\n")
                   .arg(contentType)
                   .arg(content.size()) +
               QString::fromUtf8(content);
    } else {
        return "HTTP/1.1 404 Not Found\r\n\r\n";
    }
}

QString WebServer::handleApiRequest(const QString &method, const QString &path,
                                    const QString &body, QTcpSocket *client)
{
    QJsonDocument jsonDoc;
    QString sessionId;

    if (!body.isEmpty()) {
        QJsonParseError parseError;
        jsonDoc = QJsonDocument::fromJson(body.toUtf8(), &parseError);
        if (parseError.error != QJsonParseError::NoError && !path.contains("calculate")) {
            return generateJsonResponse({{"success", false}, {"error", "Invalid JSON"}});
        }

        if (!jsonDoc.isNull()) {
            QJsonObject jsonObj = jsonDoc.object();
            if (jsonObj.contains("sessionId")) {
                sessionId = jsonObj["sessionId"].toString();
            }
        }
    }
    if (path == "register" && method == "POST") {
        return handleRegister(jsonDoc.object());
    }
    else if (path == "login" && method == "POST") {
        return handleLogin(jsonDoc.object(), client);
    }
    else if (path == "logout" && method == "GET") {
        return handleLogout(client);
    }
    else if (path == "plot" && method == "POST") {
        return handlePlotGraph(jsonDoc.object(), sessionId);
    }
    else if (path == "history" && (method == "POST" || method == "GET")) {
        return handleGetHistory(sessionId.isEmpty() ? QString() : sessionId);
    }
    else if (path == "calculate" && method == "POST") {
        return handleCalculate(jsonDoc.object());
    }
    else if (path == "delete" && method == "POST") {
        return handleDeleteGraph(jsonDoc.object(), sessionId);
    }
    else if (path == "clearHistory" && method == "POST") {
        return handleClearHistory(sessionId);
    } else if (path == "derivative" && method == "POST") {
        return handleDerivative(jsonDoc.object());
    } else {
        return generateJsonResponse({{"success", false}, {"error", "API endpoint not found"}});
    }
}

QString WebServer::handleRegister(const QJsonObject &data)
{
    QString username = data["username"].toString();
    QString password = data["password"].toString();

    if (username.isEmpty() || password.isEmpty()) {
        return generateJsonResponse({{"success", false}, {"error", "Username and password required"}});
    }

    if (username.length() < 3) {
        return generateJsonResponse({{"success", false}, {"error", "Имя пользователя должно состоять из 3 и болеее символов"}});
    }

    if (password.length() < 6) {
        return generateJsonResponse({{"success", false}, {"error", "Пароль должен состоять из 6 и более символов"}});
    }

    db.transaction();

    try {
        QSqlQuery checkQuery;
        checkQuery.prepare("SELECT id FROM users WHERE username = :username");
        checkQuery.bindValue(":username", username);

        if (!checkQuery.exec()) {
            db.rollback();
            return generateJsonResponse({{"success", false}, {"error", "Database error: " + checkQuery.lastError().text()}});
        }

        if (checkQuery.next()) {
            db.rollback();
            return generateJsonResponse({{"success", false}, {"error", "Пользователь уже существует"}});
        }

        QByteArray hash = QCryptographicHash::hash(password.toUtf8(), QCryptographicHash::Sha256);
        QString hashStr = QString(hash.toHex());

        QSqlQuery insertQuery;
        insertQuery.prepare("INSERT INTO users (username, password) VALUES (:username, :password)");
        insertQuery.bindValue(":username", username);
        insertQuery.bindValue(":password", hashStr);

        if (!insertQuery.exec()) {
            db.rollback();
            return generateJsonResponse({{"success", false}, {"error", "Registration failed: " + insertQuery.lastError().text()}});
        }

        db.commit();
        return generateJsonResponse({
            {"success", true},
            {"message", "User registered successfully"}
        });
    } catch (...) {
        db.rollback();
        return generateJsonResponse({{"success", false}, {"error", "Registration failed due to transaction error"}});
    }
}

QString WebServer::handleLogin(const QJsonObject &data, QTcpSocket *client)
{
    QString username = data["username"].toString();
    QString password = data["password"].toString();

    if (username.isEmpty() || password.isEmpty()) {
        return generateJsonResponse({{"success", false}, {"error", "Username and password required"}});
    }

    QSqlQuery query;
    query.prepare("SELECT id, password FROM users WHERE username = :username");
    query.bindValue(":username", username);

    if (!query.exec()) {
        return generateJsonResponse({{"success", false}, {"error", "Database error: " + query.lastError().text()}});
    }

    if (!query.next()) {
        return generateJsonResponse({{"success", false}, {"error", "Пользователь не найден"}});
    }

    int userId = query.value(0).toInt();
    QString storedHash = query.value(1).toString();

    QByteArray hash = QCryptographicHash::hash(password.toUtf8(), QCryptographicHash::Sha256);
    QString hashStr = QString(hash.toHex());

    if (storedHash != hashStr) {
        return generateJsonResponse({{"success", false}, {"error", "Неправильный пароль"}});
    }

    QString sessionId = createSession(username);
    clientSessions[client] = sessionId;

    qDebug() << "User" << username << "logged in, session:" << sessionId;

    return generateJsonResponse({
        {"success", true},
        {"message", "Login successful"},
        {"username", username},
        {"sessionId", sessionId}
    });
}

QString WebServer::createSession(const QString &username)
{
    QString timestamp = QDateTime::currentDateTime().toString("yyyyMMddhhmmsszzz");
    QString random = QString::number(QRandomGenerator::global()->generate64(), 16);
    return username + "_" + timestamp + "_" + random;
}

bool WebServer::validateSession(const QString &sessionId, QString &username)
{
    if (sessionId.contains("_")) {
        QStringList parts = sessionId.split("_");
        if (parts.size() >= 3) {
            username = parts[0];
            return true;
        }
    }
    return false;
}

QString WebServer::handlePlotGraph(const QJsonObject &data, const QString &sessionId)
{
    QString function = data["function"].toString();
    QJsonArray pointsArray = data["points"].toArray();
    double fromX = data["fromX"].toDouble();
    double toX = data["toX"].toDouble();
    if (sessionId.isEmpty()) {
        return generateJsonResponse({{"success", false}, {"error", "Session ID required"}});
    }

    QString username;
    if (!validateSession(sessionId, username)) {
        return generateJsonResponse({{"success", false}, {"error", "Invalid session"}});
    }

    QSqlQuery userQuery;
    userQuery.prepare("SELECT id FROM users WHERE username = :username");
    userQuery.bindValue(":username", username);

    if (!userQuery.exec()) {
        return generateJsonResponse({{"success", false}, {"error", "Database error: " + userQuery.lastError().text()}});
    }

    if (!userQuery.next()) {
        return generateJsonResponse({{"success", false}, {"error", "User not found"}});
    }

    int userId = userQuery.value(0).toInt();

    QString pointsStr;
    for (const QJsonValue &pointVal : pointsArray) {
        QJsonObject point = pointVal.toObject();
        double x = point["x"].toDouble();
        double y = point["y"].toDouble();
        pointsStr += QString::number(x, 'f', 10) + "," + QString::number(y, 'f', 10) + ";";
    }

    db.transaction();

    try {
        QSqlQuery insertQuery;
        insertQuery.prepare(
            "INSERT INTO graphs (user_id, function, points, from_x, to_x) "
            "VALUES (:user_id, :function, :points, :from_x, :to_x)"
            );
        insertQuery.bindValue(":user_id", userId);
        insertQuery.bindValue(":function", function);
        insertQuery.bindValue(":points", pointsStr);
        insertQuery.bindValue(":from_x", fromX);
        insertQuery.bindValue(":to_x", toX);

        if (!insertQuery.exec()) {
            db.rollback();
            return generateJsonResponse({{"success", false}, {"error", "Failed to save graph: " + insertQuery.lastError().text()}});
        }

        db.commit();

        return generateJsonResponse({
            {"success", true},
            {"message", "Graph saved successfully"},
            {"pointsCount", pointsArray.size()}
        });
    } catch (...) {
        db.rollback();
        return generateJsonResponse({{"success", false}, {"error", "Failed to save graph due to transaction error"}});
    }
}

QString WebServer::handleGetHistory(const QString &sessionId)
{
    if (sessionId.isEmpty()) {
        return generateJsonResponse({{"success", false}, {"error", "Not logged in"}});
    }

    QString username;
    if (!validateSession(sessionId, username)) {
        return generateJsonResponse({{"success", false}, {"error", "Invalid session"}});
    }

    QSqlQuery userQuery;
    userQuery.prepare("SELECT id FROM users WHERE username = :username");
    userQuery.bindValue(":username", username);

    if (!userQuery.exec()) {
        return generateJsonResponse({{"success", false}, {"error", "Database error: " + userQuery.lastError().text()}});
    }

    if (!userQuery.next()) {
        return generateJsonResponse({{"success", false}, {"error", "User not found"}});
    }

    int userId = userQuery.value(0).toInt();

    QSqlQuery historyQuery;
    historyQuery.prepare(
        "SELECT id, function, points, from_x, to_x, "
        "to_char(created_at, 'YYYY-MM-DD HH24:MI:SS') as created_at "
        "FROM graphs WHERE user_id = :user_id ORDER BY created_at DESC LIMIT 20"
        );
    historyQuery.bindValue(":user_id", userId);

    if (!historyQuery.exec()) {
        return generateJsonResponse({{"success", false}, {"error", "Database error: " + historyQuery.lastError().text()}});
    }

    QJsonArray historyArray;
    int count = 0;
    while (historyQuery.next()) {
        int graphId = historyQuery.value(0).toInt();
        QString function = historyQuery.value(1).toString();
        QString points = historyQuery.value(2).toString();
        double fromX = historyQuery.value(3).toDouble();
        double toX = historyQuery.value(4).toDouble();
        QString date = historyQuery.value(5).toString();

        QJsonObject historyItem;
        historyItem["id"] = graphId;
        historyItem["function"] = function;
        historyItem["points"] = points;
        historyItem["fromX"] = fromX;
        historyItem["toX"] = toX;
        historyItem["date"] = date;
        historyItem["pointsCount"] = points.split(";", Qt::SkipEmptyParts).size();

        historyArray.append(historyItem);
        count++;
    }

    return generateJsonResponse({
        {"success", true},
        {"history", historyArray},
        {"count", historyArray.size()}
    });
}

QString WebServer::handleDeleteGraph(const QJsonObject &data, const QString &sessionId)
{
    int graphId = data["graphId"].toInt();
    if (sessionId.isEmpty()) {
        return generateJsonResponse({{"success", false}, {"error", "Not logged in"}});
    }

    QString username;
    if (!validateSession(sessionId, username)) {
        return generateJsonResponse({{"success", false}, {"error", "Invalid session"}});
    }

    QSqlQuery userQuery;
    userQuery.prepare("SELECT id FROM users WHERE username = :username");
    userQuery.bindValue(":username", username);

    if (!userQuery.exec() || !userQuery.next()) {
        return generateJsonResponse({{"success", false}, {"error", "User not found"}});
    }

    int userId = userQuery.value(0).toInt();
    QSqlQuery deleteQuery;
    deleteQuery.prepare("DELETE FROM graphs WHERE id = :id AND user_id = :user_id");
    deleteQuery.bindValue(":id", graphId);
    deleteQuery.bindValue(":user_id", userId);

    if (!deleteQuery.exec()) {
        return generateJsonResponse({{"success", false}, {"error", "Delete failed: " + deleteQuery.lastError().text()}});
    }
    return generateJsonResponse({
        {"success", true},
        {"message", "Graph deleted successfully"}
    });
}

QString WebServer::handleClearHistory(const QString &sessionId)
{
    if (sessionId.isEmpty()) {
        return generateJsonResponse({{"success", false}, {"error", "Not logged in"}});
    }

    QString username;
    if (!validateSession(sessionId, username)) {
        return generateJsonResponse({{"success", false}, {"error", "Invalid session"}});
    }

    QSqlQuery userQuery;
    userQuery.prepare("SELECT id FROM users WHERE username = :username");
    userQuery.bindValue(":username", username);

    if (!userQuery.exec() || !userQuery.next()) {
        return generateJsonResponse({{"success", false}, {"error", "User not found"}});
    }

    int userId = userQuery.value(0).toInt();

    QSqlQuery deleteQuery;
    deleteQuery.prepare("DELETE FROM graphs WHERE user_id = :user_id");
    deleteQuery.bindValue(":user_id", userId);

    if (!deleteQuery.exec()) {
        return generateJsonResponse({{"success", false}, {"error", "Clear failed: " + deleteQuery.lastError().text()}});
    }
    return generateJsonResponse({
        {"success", true},
        {"message", "All history cleared successfully"}
    });
}

QString WebServer::handleLogout(QTcpSocket *client)
{
    QString clientInfo = client ? QString("%1:%2").arg(client->peerAddress().toString()).arg(client->peerPort()) : "unknown";
    clientSessions.remove(client);
    return generateJsonResponse({
        {"success", true},
        {"message", "Logged out successfully"}
    });
}
QString WebServer::generateJsonResponse(const QJsonObject &json)
{
    QJsonDocument doc(json);
    QString jsonStr = QString::fromUtf8(doc.toJson());

    return "HTTP/1.1 200 OK\r\n"
           "Content-Type: application/json\r\n"
           "Access-Control-Allow-Origin: *\r\n"
           "Connection: close\r\n"
           "\r\n" + jsonStr;
}

QString WebServer::handleCalculate(const QJsonObject &data)
{
    QString expression = data["expression"].toString();
    double from = data["from"].toDouble(-5.0);
    double to = data["to"].toDouble(5.0);
    int points = data["points"].toInt(100);

    if (expression.isEmpty()) {
        return generateJsonResponse({{"success", false}, {"error", "Пустое выражение"}});
    }

    if (from >= to) {
        return generateJsonResponse({{"success", false}, {"error", "Неверный диапазон"}});
    }

    if (points < 10 || points > 10000) {
        return generateJsonResponse({{"success", false}, {"error", "Количество точек должно быть от 10 до 10000"}});
    }

    MathParser parser;
    QString error;

    if (!parser.validate(expression, error)) {
        if (error.startsWith("Ошибка: ")) {
            error = error.mid(8);
        }

        return generateJsonResponse({{"success", false}, {"error", error}});
    }

    QString exprLower = expression.toLower();
    bool isTan = exprLower.contains("tan") || exprLower.contains("tg");
    bool isCot = exprLower.contains("cot") || exprLower.contains("ctg");
    bool hasAsymptotes = isTan || isCot;

    if (hasAsymptotes) {
        points = std::min(points * 2, 2000);
    }

    QJsonArray pointsArray;
    double step = (to - from) / (points - 1);
    int validPoints = 0;

    double prevY = 0;
    bool prevValid = false;

    for (int i = 0; i < points; i++) {
        double x = from + i * step;
        double y = 0;
        bool pointValid = false;

        try {
            y = parser.evaluate(expression, x);

            if (hasAsymptotes) {
                if (isTan) {
                    double remainder = std::fmod(x + M_PI/2, M_PI);
                    if (std::abs(remainder) < 1e-6 || std::abs(remainder - M_PI) < 1e-6) {
                        QJsonObject point;
                        point["x"] = x;
                        point["y"] = QJsonValue::Null;
                        pointsArray.append(point);
                        prevValid = false;
                        continue;
                    }
                }

                if (isCot) {
                    double remainder = std::fmod(x, M_PI);
                    if (std::abs(remainder) < 1e-6) {
                        QJsonObject point;
                        point["x"] = x;
                        point["y"] = QJsonValue::Null;
                        pointsArray.append(point);
                        prevValid = false;
                        continue;
                    }
                }

                if (std::abs(y) > 100.0) {
                    y = (y > 0) ? 100.0 : -100.0;
                }
            }

            if (!std::isnan(y) && std::isfinite(y)) {
                pointValid = true;
            }
        } catch (const std::exception &e) {
        }

        if (pointValid) {
            QJsonObject point;
            point["x"] = x;
            point["y"] = y;
            pointsArray.append(point);
            validPoints++;
            prevY = y;
            prevValid = true;
        } else if (prevValid) {
            QJsonObject point;
            point["x"] = x;
            point["y"] = QJsonValue::Null;
            pointsArray.append(point);
            prevValid = false;
        }
    }

    if (validPoints == 0) {
        return generateJsonResponse({
            {"success", false},
            {"error", "Не удалось вычислить ни одной точки для выражения: " + expression}
        });
    }
    return generateJsonResponse({
        {"success", true},
        {"expression", expression},
        {"pointsCount", validPoints},
        {"points", pointsArray},
        {"hasAsymptotes", hasAsymptotes}
    });
}

QString WebServer::handleDerivative(const QJsonObject &data)
{
    QString expression = data["expression"].toString();
    double from = data["from"].toDouble(-5.0);
    double to = data["to"].toDouble(5.0);
    int points = data["points"].toInt(100);
    double h = data["h"].toDouble(1e-5);

    if (expression.isEmpty()) {
        return generateJsonResponse({{"success", false}, {"error", "Пустое выражение"}});
    }

    if (from >= to) {
        return generateJsonResponse({{"success", false}, {"error", "Неверный диапазон"}});
    }

    if (points < 10 || points > 10000) {
        return generateJsonResponse({{"success", false}, {"error", "Количество точек должно быть от 10 до 10000"}});
    }

    if (h <= 0) {
        h = 1e-5;
    }

    MathParser parser;
    QString error;

    if (!parser.validate(expression, error)) {
        if (error.startsWith("Ошибка: ")) {
            error = error.mid(8);
        }
        return generateJsonResponse({{"success", false}, {"error", error}});
    }

    QVector<QPointF> derivativePoints = parser.calculateDerivative(expression, from, to, points, h);

    if (derivativePoints.isEmpty()) {
        return generateJsonResponse({
            {"success", false},
            {"error", "Не удалось вычислить производную для выражения: " + expression}
        });
    }

    QJsonArray pointsArray;
    int validPoints = 0;

    for (const QPointF &point : derivativePoints) {
        QJsonObject jsonPoint;
        jsonPoint["x"] = point.x();

        if (std::isnan(point.y())) {
            jsonPoint["y"] = QJsonValue::Null;
        } else {
            jsonPoint["y"] = point.y();
            validPoints++;
        }

        pointsArray.append(jsonPoint);
    }
    return generateJsonResponse({
        {"success", true},
        {"expression", expression},
        {"derivative", "f'(x) ≈ Δy/Δx"},
        {"pointsCount", validPoints},
        {"points", pointsArray},
        {"method", "central_difference"},
        {"step", h}
    });
}
