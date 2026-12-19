#pragma once

#include <QObject>
#include <QSocketNotifier>

#include <memory>
#include <string>
#include <vector>

namespace hyprcapture::plasma {

class SessionLockServer final : public QObject {
    Q_OBJECT
  public:
    explicit SessionLockServer(QObject* parent = nullptr);
    ~SessionLockServer() override;

    bool start(std::string* errorOut = nullptr);
    void stop();

    [[nodiscard]] bool        isLocked() const { return m_locked; }
    [[nodiscard]] std::string generation() const { return m_generation; }

  Q_SIGNALS:
    void lockStateChanged(bool locked);

  private Q_SLOTS:
    void onScreenSaverActiveChanged(bool active);
    void onAcceptClient();

  private:
    void rotateGeneration();
    void disconnectAllClients(bool notifyLocked);

    std::string                      m_socketPath;
    std::string                      m_generation;
    bool                             m_locked = false;
    int                              m_listenFd = -1;
    std::unique_ptr<QSocketNotifier> m_notifier;
    std::vector<int>                 m_clients;
};

} // namespace hyprcapture::plasma
