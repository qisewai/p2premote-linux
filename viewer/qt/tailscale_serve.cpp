#include "tailscale_serve.h"
#include "../../host/service_protocol.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <shlobj.h>

namespace {
bool occupied(const QJsonObject& config) {
    if (config.value("TCP").toObject().contains("27890")) return true;
    const auto foreground = config.value("Foreground").toObject();
    for (const auto& entry : foreground) {
        if (occupied(entry.toObject())) return true;
    }
    return false;
}
} // namespace

TailscaleServe::TailscaleServe() {
    PWSTR root{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &root))) return;
    cli_ = QString::fromWCharArray(root) + QStringLiteral("/Tailscale/tailscale.exe");
    CoTaskMemFree(root);
    job_.attach(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job_ || !SetInformationJobObject(job_.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        job_.close();
        return;
    }
    timer_.setSingleShot(true);
    connect(&timer_, &QTimer::timeout, this, [this] {
        if (process_.state() == QProcess::NotRunning) start(Step::node);
        else process_.kill();
    });
    process_.setStandardErrorFile(QProcess::nullDevice());
    process_.setStandardInputFile(QProcess::nullDevice());
    process_.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
        args->flags |= CREATE_NO_WINDOW;
    });
    connect(&process_, &QProcess::started, this, [this] {
        if (!port_) return process_.kill();
        if (step_ != Step::serve) return;
        const winrt::handle child{OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE,
            static_cast<DWORD>(process_.processId()))};
        if (!child || !AssignProcessToJobObject(job_.get(), child.get())) process_.kill();
    });
    connect(&process_, &QProcess::readyReadStandardOutput, this, [this] {
        output_ += process_.readAllStandardOutput();
        if (output_.size() > 1024 * 1024) return process_.kill();
        if (step_ == Step::serve && output_.contains(("https://" + expected_ + "/").toUtf8())) {
            active_ = expected_;
            timer_.stop();
        }
    });
    connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) retry();
    });
    connect(&process_, &QProcess::finished, this, &TailscaleServe::finished);
}

TailscaleServe::~TailscaleServe() {
    setBackendPort(0);
    process_.disconnect(this);
    job_.close();
    if (process_.state() != QProcess::NotRunning) process_.waitForFinished(1000);
}

void TailscaleServe::setBackendPort(quint16 port) {
    if (port_ == port || !job_) return;
    port_ = port;
    active_.clear();
    timer_.stop();
    if (process_.state() != QProcess::NotRunning) process_.kill();
    else if (port_) start(Step::node);
}

void TailscaleServe::retry() {
    active_.clear();
    if (port_) timer_.start(30000);
}

void TailscaleServe::start(Step step) {
    if (!port_ || !QFileInfo::exists(cli_)) return retry();
    step_ = step;
    output_.clear();
    QStringList args;
    switch (step) {
    case Step::node: args = {"status", "--json", "--peers=false"}; break;
    case Step::routes: args = {"serve", "status", "--json"}; break;
    case Step::serve:
        args = {"serve", "--https=27890", QStringLiteral("https+insecure://127.0.0.1:%1").arg(port_)};
        break;
    }
    timer_.start(8000);
    process_.start(cli_, args);
}

void TailscaleServe::finished(int code, QProcess::ExitStatus status) {
    timer_.stop();
    if (!port_ || code || status != QProcess::NormalExit || step_ == Step::serve) return retry();
    const auto json = QJsonDocument::fromJson(output_ + process_.readAllStandardOutput());
    if (!json.isObject()) return retry();
    const auto config = json.object();
    if (step_ == Step::node) {
        auto name = config.value("Self").toObject().value("DNSName").toString();
        if (name.endsWith('.')) name.chop(1);
        expected_ = name + ":27890";
        if (config.value("BackendState").toString() != "Running" ||
            !config.value("CertDomains").toArray().contains(name) ||
            !p2premote::service::ValidServeAuthority(expected_.toStdString())) return retry();
        start(Step::routes);
    } else if (!occupied(config)) {
        start(Step::serve);
    } else {
        retry();
    }
}
