#include "task_runner.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr size_t kChunkSize = 65536;

struct FdReadCtx {
    int fd{-1};
};

ptrdiff_t fdStreamRead(void* ctxPtr, void* buf, size_t len, int32_t* outErrno) {
    auto* ctx = static_cast<FdReadCtx*>(ctxPtr);
    ssize_t r = ::read(ctx->fd, buf, len);
    if (r < 0 && outErrno) {
        *outErrno = errno;
    }
    return static_cast<ptrdiff_t>(r);
}

void writeUstarOctal(char* dst, size_t width, uint64_t value) {
    std::memset(dst, '0', width - 1);
    dst[width - 1] = '\0';
    for (size_t i = width - 1; i > 0; --i) {
        dst[i - 1] = static_cast<char>('0' + (value & 7u));
        value >>= 3;
    }
}

bool buildUstarHeader(const QString& entryName, uint64_t size, char outHeader[512]) {
    std::memset(outHeader, 0, 512);
    QByteArray nameBytes = entryName.toUtf8();
    if (nameBytes.size() > 100) {
        nameBytes = nameBytes.right(100);
    }
    std::memcpy(outHeader, nameBytes.constData(), static_cast<size_t>(nameBytes.size()));

    writeUstarOctal(outHeader + 100, 8, 0644);
    writeUstarOctal(outHeader + 108, 8, 0);
    writeUstarOctal(outHeader + 116, 8, 0);
    writeUstarOctal(outHeader + 124, 12, size);
    writeUstarOctal(outHeader + 136, 12, 1700000000ULL);
    std::memset(outHeader + 148, ' ', 8);
    outHeader[156] = '0';
    std::memcpy(outHeader + 257, "ustar", 6);
    outHeader[263] = '0';
    outHeader[264] = '0';

    unsigned int sum = 0;
    for (int i = 0; i < 512; ++i) {
        sum += static_cast<unsigned char>(outHeader[i]);
    }
    writeUstarOctal(outHeader + 148, 7, sum);
    outHeader[155] = ' ';
    return true;
}

bool createSimulatedFile(const QString& path, uint64_t bytes, uint8_t seed) {
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    std::vector<char> block(kChunkSize);
    for (size_t i = 0; i < kChunkSize; ++i) {
        block[i] = static_cast<char>((i * 17u + seed) & 0xFFu);
    }
    uint64_t remaining = bytes;
    while (remaining > 0) {
        qint64 toWrite = static_cast<qint64>(std::min<uint64_t>(remaining, kChunkSize));
        if (f.write(block.data(), toWrite) != toWrite) {
            return false;
        }
        remaining -= static_cast<uint64_t>(toWrite);
    }
    f.close();
    return true;
}

struct PreparedFiles {
    QStringList inputs;
    QString outputPath;
    bool valid{false};
    QString errorMsg;
};

PreparedFiles prepareInputs(const TaskParams& params,
                            QTemporaryDir& tempDir,
                            const TaskLogCallback& logCb) {
    PreparedFiles pf;
    if (params.useSimulation) {
        if (!tempDir.isValid()) {
            pf.errorMsg = QStringLiteral("无法创建临时模拟目录");
            return pf;
        }
        const int count = (params.op == OperationType::Copy) ? 1 : std::max(1, params.simFileCount);
        const uint64_t each = std::max<uint64_t>(4096ULL, params.simTotalBytes / static_cast<uint64_t>(count));

        for (int i = 0; i < count; ++i) {
            QString name = (count == 1)
                               ? QStringLiteral("sim_payload.bin")
                               : QStringLiteral("sim_part_%1.bin").arg(i + 1, 2, 10, QLatin1Char('0'));
            QString full = tempDir.filePath(name);
            if (!createSimulatedFile(full, each, static_cast<uint8_t>(i * 37 + 11))) {
                pf.errorMsg = QStringLiteral("创建模拟输入文件失败: %1").arg(full);
                return pf;
            }
            pf.inputs.push_back(full);
        }

        if (params.op == OperationType::Copy) {
            pf.outputPath = tempDir.filePath(QStringLiteral("sim_payload.copy.bin"));
        } else if (params.op == OperationType::Move) {
            QDir(tempDir.path()).mkdir(QStringLiteral("moved_dest"));
            pf.outputPath = tempDir.filePath(QStringLiteral("moved_dest"));
        } else if (params.op == OperationType::Tar) {
            pf.outputPath = tempDir.filePath(QStringLiteral("archive.tar"));
        }

        if (logCb) {
            logCb(QStringLiteral("[Sim] 已生成 %1 个模拟测试文件 (%2)")
                      .arg(count)
                      .arg(tempDir.path()));
        }
        pf.valid = true;
        return pf;
    }

    if (params.sourcePaths.isEmpty()) {
        pf.errorMsg = QStringLiteral("请先选择至少一个源文件");
        return pf;
    }
    for (const QString& p : params.sourcePaths) {
        QFileInfo fi(p);
        if (!fi.exists() || !fi.isFile()) {
            pf.errorMsg = QStringLiteral("无效的源文件: %1").arg(p);
            return pf;
        }
    }
    if (params.op != OperationType::Md5sum && params.targetPath.trimmed().isEmpty()) {
        pf.errorMsg = QStringLiteral("请先指定目标输出路径");
        return pf;
    }

    pf.inputs = params.sourcePaths;
    pf.outputPath = params.targetPath;
    pf.valid = true;
    return pf;
}

TaskResult runCopy(const std::shared_ptr<pvu::Session>& session,
                   const PreparedFiles& pf,
                   const TaskParams& params,
                   const TaskLogCallback& logCb) {
    TaskResult res;

    if (pf.inputs.size() == 1) {
        QFileInfo inInfo(pf.inputs.first());
        QString outFile = pf.outputPath;
        QFileInfo outInfo(outFile);
        if (outInfo.isDir()) {
            outFile = QDir(outFile).filePath(inInfo.fileName());
        }

        QByteArray inBytes = pf.inputs.first().toUtf8();
        QByteArray outBytes = outFile.toUtf8();
        int inFd = ::open(inBytes.constData(), O_RDONLY);
        if (inFd < 0) {
            res.status = PVU_ERR_IO;
            res.summary = QStringLiteral("打开源文件失败: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
            return res;
        }
        int outFd = ::open(outBytes.constData(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (outFd < 0) {
            ::close(inFd);
            res.status = PVU_ERR_IO;
            res.summary = QStringLiteral("打开目标文件失败: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
            return res;
        }

        pvu_transfer_config_t tcfg;
        pvu_transfer_config_init(&tcfg);
        QByteArray labelUtf8 = QStringLiteral("cp %1").arg(inInfo.fileName()).toUtf8();
        tcfg.label = labelUtf8.constData();
        tcfg.output_fd = outFd;
        tcfg.buffer_size = kChunkSize;

        FdReadCtx rctx{inFd};
        if (params.indeterminate) {
            // Use custom read_fn with size_known=false so pvu_transfer_run avoids fd fstat detection
            tcfg.input_fd = -1;
            tcfg.read_fn = fdStreamRead;
            tcfg.stream_ctx = &rctx;
            tcfg.size_known = false;
            tcfg.total_size = 0;
            if (logCb) {
                logCb(QStringLiteral("[API] 调用 pvu_transfer_run(read_fn, size_known=false) 演示未知总量流复制"));
            }
        } else {
            tcfg.input_fd = inFd;
            tcfg.size_known = true;
            tcfg.total_size = static_cast<uint64_t>(inInfo.size());
            if (logCb) {
                logCb(QStringLiteral("[API] 调用 pvu_transfer_run(input_fd, output_fd) 执行复制 (支持零拷贝与令牌桶限速)"));
            }
        }

        res.status = pvu_transfer_run(session->native_handle(), &tcfg);
        ::close(inFd);
        ::close(outFd);

        if (res.status == PVU_ERR_CANCELLED) {
            QFile::remove(outFile);
            res.summary = QStringLiteral("cp 已取消，已清理未完成目标文件");
        } else if (res.status == PVU_OK) {
            res.itemNotes.push_back({labelUtf8, QStringLiteral("已复制到 %1").arg(QFileInfo(outFile).fileName())});
            res.summary = QStringLiteral("cp 完成: %1").arg(outFile);
        } else {
            res.summary = QStringLiteral("cp 失败 (status=%1)").arg(static_cast<int>(res.status));
        }
        return res;
    }

    // Multiple files copy using multi-item pvu::Item
    if (logCb) {
        logCb(QStringLiteral("[API] 多文件 cp：为每个文件创建 pvu::Item 并实时聚合总进度"));
    }
    QDir outDir(pf.outputPath);
    if (!outDir.exists()) {
        outDir.mkpath(QStringLiteral("."));
    }

    std::vector<char> buf(kChunkSize);
    for (const QString& srcPath : pf.inputs) {
        QFileInfo fi(srcPath);
        QString dstPath = outDir.filePath(fi.fileName());
        auto totalOpt = params.indeterminate ? std::optional<uint64_t>(std::nullopt)
                                             : std::optional<uint64_t>(static_cast<uint64_t>(fi.size()));
        pvu::Item item = session->add_item(
            QStringLiteral("cp %1").arg(fi.fileName()).toStdString(),
            totalOpt,
            PVU_UNIT_BYTES,
            srcPath.toStdString());

        QFile inFile(srcPath);
        QFile outFile(dstPath);
        if (!inFile.open(QIODevice::ReadOnly) || !outFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            item.fail(PVU_ERR_IO, errno, "open failed");
            session->finish();
            res.status = PVU_ERR_IO;
            res.summary = QStringLiteral("cp 打开文件失败: %1").arg(fi.fileName());
            return res;
        }

        for (;;) {
            if (session->wait_if_paused(-1) == PVU_ERR_CANCELLED) {
                outFile.close();
                QFile::remove(dstPath);
                item.finish();
                session->finish();
                res.status = PVU_ERR_CANCELLED;
                res.summary = QStringLiteral("cp 已取消");
                return res;
            }
            qint64 nr = inFile.read(buf.data(), static_cast<qint64>(kChunkSize));
            if (nr < 0) {
                outFile.close();
                QFile::remove(dstPath);
                item.fail(PVU_ERR_IO, errno, "read failed");
                session->finish();
                res.status = PVU_ERR_IO;
                res.summary = QStringLiteral("cp 读取失败");
                return res;
            }
            if (nr == 0) {
                break;
            }
            if (session->throttle_acquire(static_cast<uint64_t>(nr)) == PVU_ERR_CANCELLED) {
                outFile.close();
                QFile::remove(dstPath);
                item.finish();
                session->finish();
                res.status = PVU_ERR_CANCELLED;
                res.summary = QStringLiteral("cp 已取消");
                return res;
            }
            if (outFile.write(buf.data(), nr) != nr) {
                outFile.close();
                QFile::remove(dstPath);
                item.fail(PVU_ERR_IO, errno, "write failed");
                session->finish();
                res.status = PVU_ERR_IO;
                res.summary = QStringLiteral("cp 写入失败");
                return res;
            }
            item.advance(static_cast<uint64_t>(nr));
        }

        item.finish();
        res.itemNotes.push_back({QStringLiteral("cp %1").arg(fi.fileName()), QStringLiteral("复制完成")});
    }

    session->finish();
    res.status = PVU_OK;
    res.summary = QStringLiteral("cp 完成 (%1 个文件)").arg(pf.inputs.size());
    return res;
}

TaskResult runMove(const std::shared_ptr<pvu::Session>& session,
                   const PreparedFiles& pf,
                   const TaskParams& params,
                   const TaskLogCallback& logCb) {
    TaskResult res;
    if (logCb) {
        logCb(QStringLiteral("[API] mv 两阶段演示：流式复制 (advance/throttle) + set_label('[verify/unlink]') 移除源文件"));
    }

    QFileInfo dstMeta(pf.outputPath);
    bool targetIsDir = (pf.inputs.size() > 1) || dstMeta.isDir() || params.useSimulation;
    if (targetIsDir) {
        QDir().mkpath(pf.outputPath);
    }

    std::vector<char> buf(kChunkSize);
    for (const QString& srcPath : pf.inputs) {
        QFileInfo fi(srcPath);
        QString dstPath = targetIsDir ? QDir(pf.outputPath).filePath(fi.fileName()) : pf.outputPath;
        QString baseLabel = QStringLiteral("mv %1").arg(fi.fileName());

        auto totalOpt = params.indeterminate ? std::optional<uint64_t>(std::nullopt)
                                             : std::optional<uint64_t>(static_cast<uint64_t>(fi.size()));
        pvu::Item item = session->add_item(baseLabel.toStdString(), totalOpt, PVU_UNIT_BYTES, srcPath.toStdString());

        QFile inFile(srcPath);
        QFile outFile(dstPath);
        if (!inFile.open(QIODevice::ReadOnly) || !outFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            item.fail(PVU_ERR_IO, errno, "open failed");
            session->finish();
            res.status = PVU_ERR_IO;
            res.summary = QStringLiteral("mv 打开文件失败: %1").arg(fi.fileName());
            return res;
        }

        uint64_t copied = 0;
        for (;;) {
            if (session->wait_if_paused(-1) == PVU_ERR_CANCELLED) {
                outFile.close();
                QFile::remove(dstPath);
                item.finish();
                session->finish();
                res.status = PVU_ERR_CANCELLED;
                res.summary = QStringLiteral("mv 已取消，源文件保留完整");
                return res;
            }
            qint64 nr = inFile.read(buf.data(), static_cast<qint64>(kChunkSize));
            if (nr < 0) {
                outFile.close();
                QFile::remove(dstPath);
                item.fail(PVU_ERR_IO, errno, "read failed");
                session->finish();
                res.status = PVU_ERR_IO;
                res.summary = QStringLiteral("mv 读取失败");
                return res;
            }
            if (nr == 0) {
                break;
            }
            if (session->throttle_acquire(static_cast<uint64_t>(nr)) == PVU_ERR_CANCELLED) {
                outFile.close();
                QFile::remove(dstPath);
                item.finish();
                session->finish();
                res.status = PVU_ERR_CANCELLED;
                res.summary = QStringLiteral("mv 已取消，源文件保留完整");
                return res;
            }
            if (outFile.write(buf.data(), nr) != nr) {
                outFile.close();
                QFile::remove(dstPath);
                item.fail(PVU_ERR_IO, errno, "write failed");
                session->finish();
                res.status = PVU_ERR_IO;
                res.summary = QStringLiteral("mv 写入失败");
                return res;
            }
            copied += static_cast<uint64_t>(nr);
            item.advance(static_cast<uint64_t>(nr));
        }

        inFile.close();
        outFile.flush();
        outFile.close();

        // Phase 2: dynamic label update & remove original source
        QString verifyLabel = QStringLiteral("[verify/unlink] %1").arg(fi.fileName());
        item.set_label(verifyLabel.toStdString());
        if (QFileInfo(dstPath).size() != static_cast<qint64>(copied) || !QFile::remove(srcPath)) {
            item.fail(PVU_ERR_IO, errno, "verify/unlink failed");
            session->finish();
            res.status = PVU_ERR_IO;
            res.summary = QStringLiteral("mv 校验或移除源文件失败: %1").arg(fi.fileName());
            return res;
        }
        item.finish();
        res.itemNotes.push_back({verifyLabel, QStringLiteral("已移动并移除源文件")});
    }

    session->finish();
    res.status = PVU_OK;
    res.summary = QStringLiteral("mv 完成 (%1 个文件)").arg(pf.inputs.size());
    return res;
}

TaskResult runTar(const std::shared_ptr<pvu::Session>& session,
                  const PreparedFiles& pf,
                  const TaskParams& params,
                  const TaskLogCallback& logCb) {
    TaskResult res;
    if (logCb) {
        logCb(QStringLiteral("[API] tar 归档打包：写入标准 POSIX ustar 格式，多子项聚合展示总归档进度"));
    }

    QFile tarFile(pf.outputPath);
    if (!tarFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        res.status = PVU_ERR_IO;
        res.summary = QStringLiteral("无法创建 tar 文件: %1").arg(pf.outputPath);
        return res;
    }

    std::vector<char> buf(kChunkSize);
    char header[512];
    char zeroPad[512];
    std::memset(zeroPad, 0, sizeof(zeroPad));

    for (const QString& srcPath : pf.inputs) {
        QFileInfo fi(srcPath);
        uint64_t fsize = static_cast<uint64_t>(fi.size());
        auto totalOpt = params.indeterminate ? std::optional<uint64_t>(std::nullopt)
                                             : std::optional<uint64_t>(fsize);

        QString label = QStringLiteral("tar + %1").arg(fi.fileName());
        pvu::Item item = session->add_item(label.toStdString(), totalOpt, PVU_UNIT_BYTES, srcPath.toStdString());

        QFile inFile(srcPath);
        if (!inFile.open(QIODevice::ReadOnly)) {
            tarFile.close();
            QFile::remove(pf.outputPath);
            item.fail(PVU_ERR_IO, errno, "open input failed");
            session->finish();
            res.status = PVU_ERR_IO;
            res.summary = QStringLiteral("tar 打开输入失败: %1").arg(fi.fileName());
            return res;
        }

        buildUstarHeader(fi.fileName(), fsize, header);
        if (tarFile.write(header, 512) != 512) {
            inFile.close();
            tarFile.close();
            QFile::remove(pf.outputPath);
            item.fail(PVU_ERR_IO, errno, "write header failed");
            session->finish();
            res.status = PVU_ERR_IO;
            res.summary = QStringLiteral("tar 写入文件头失败");
            return res;
        }

        uint64_t writtenData = 0;
        for (;;) {
            if (session->wait_if_paused(-1) == PVU_ERR_CANCELLED) {
                inFile.close();
                tarFile.close();
                QFile::remove(pf.outputPath);
                item.finish();
                session->finish();
                res.status = PVU_ERR_CANCELLED;
                res.summary = QStringLiteral("tar 已取消，已清理未完成归档");
                return res;
            }
            qint64 nr = inFile.read(buf.data(), static_cast<qint64>(kChunkSize));
            if (nr < 0) {
                inFile.close();
                tarFile.close();
                QFile::remove(pf.outputPath);
                item.fail(PVU_ERR_IO, errno, "read failed");
                session->finish();
                res.status = PVU_ERR_IO;
                res.summary = QStringLiteral("tar 读取失败");
                return res;
            }
            if (nr == 0) {
                break;
            }
            if (session->throttle_acquire(static_cast<uint64_t>(nr)) == PVU_ERR_CANCELLED) {
                inFile.close();
                tarFile.close();
                QFile::remove(pf.outputPath);
                item.finish();
                session->finish();
                res.status = PVU_ERR_CANCELLED;
                res.summary = QStringLiteral("tar 已取消，已清理未完成归档");
                return res;
            }
            if (tarFile.write(buf.data(), nr) != nr) {
                inFile.close();
                tarFile.close();
                QFile::remove(pf.outputPath);
                item.fail(PVU_ERR_IO, errno, "write tar body failed");
                session->finish();
                res.status = PVU_ERR_IO;
                res.summary = QStringLiteral("tar 写入归档数据失败");
                return res;
            }
            writtenData += static_cast<uint64_t>(nr);
            item.advance(static_cast<uint64_t>(nr));
        }
        inFile.close();

        uint64_t rem = writtenData % 512ULL;
        if (rem != 0) {
            qint64 padLen = static_cast<qint64>(512ULL - rem);
            if (tarFile.write(zeroPad, padLen) != padLen) {
                tarFile.close();
                QFile::remove(pf.outputPath);
                item.fail(PVU_ERR_IO, errno, "write padding failed");
                session->finish();
                res.status = PVU_ERR_IO;
                res.summary = QStringLiteral("tar 写入块对齐填充失败");
                return res;
            }
        }

        item.finish();
        res.itemNotes.push_back({label, QStringLiteral("已归档 (%1 B)").arg(writtenData)});
    }

    // Two 512-byte zero blocks mark end-of-archive
    tarFile.write(zeroPad, 512);
    tarFile.write(zeroPad, 512);
    tarFile.close();

    session->finish();
    res.status = PVU_OK;
    res.summary = QStringLiteral("tar 打包完成: %1 (%2 个条目)").arg(pf.outputPath).arg(pf.inputs.size());
    return res;
}

TaskResult runMd5sum(const std::shared_ptr<pvu::Session>& session,
                     const PreparedFiles& pf,
                     const TaskParams& params,
                     const TaskLogCallback& logCb) {
    TaskResult res;
    if (logCb) {
        logCb(QStringLiteral("[API] md5sum 校验：分块计算 MD5 并调用 item.advance() / throttle_acquire()"));
    }

    std::vector<char> buf(kChunkSize);
    for (const QString& srcPath : pf.inputs) {
        QFileInfo fi(srcPath);
        auto totalOpt = params.indeterminate ? std::optional<uint64_t>(std::nullopt)
                                             : std::optional<uint64_t>(static_cast<uint64_t>(fi.size()));
        QString label = QStringLiteral("md5 %1").arg(fi.fileName());
        pvu::Item item = session->add_item(label.toStdString(), totalOpt, PVU_UNIT_BYTES, srcPath.toStdString());

        QFile inFile(srcPath);
        if (!inFile.open(QIODevice::ReadOnly)) {
            item.fail(PVU_ERR_IO, errno, "open failed");
            session->finish();
            res.status = PVU_ERR_IO;
            res.summary = QStringLiteral("md5sum 打开文件失败: %1").arg(fi.fileName());
            return res;
        }

        QCryptographicHash hasher(QCryptographicHash::Md5);
        for (;;) {
            if (session->wait_if_paused(-1) == PVU_ERR_CANCELLED) {
                inFile.close();
                item.finish();
                session->finish();
                res.status = PVU_ERR_CANCELLED;
                res.summary = QStringLiteral("md5sum 已取消");
                return res;
            }
            qint64 nr = inFile.read(buf.data(), static_cast<qint64>(kChunkSize));
            if (nr < 0) {
                inFile.close();
                item.fail(PVU_ERR_IO, errno, "read failed");
                session->finish();
                res.status = PVU_ERR_IO;
                res.summary = QStringLiteral("md5sum 读取失败");
                return res;
            }
            if (nr == 0) {
                break;
            }
            if (session->throttle_acquire(static_cast<uint64_t>(nr)) == PVU_ERR_CANCELLED) {
                inFile.close();
                item.finish();
                session->finish();
                res.status = PVU_ERR_CANCELLED;
                res.summary = QStringLiteral("md5sum 已取消");
                return res;
            }
            hasher.addData(buf.data(), static_cast<int>(nr));
            item.advance(static_cast<uint64_t>(nr));
        }

        inFile.close();
        QString digest = QString::fromLatin1(hasher.result().toHex());
        if (logCb) {
            logCb(QStringLiteral("[MD5] %1  %2").arg(digest, fi.fileName()));
        }
        item.finish();
        res.itemNotes.push_back({label, digest});
    }

    session->finish();
    res.status = PVU_OK;
    res.summary = QStringLiteral("md5sum 完成 (%1 个文件)").arg(pf.inputs.size());
    return res;
}

} // namespace

TaskResult executeTask(const std::shared_ptr<pvu::Session>& session,
                       const TaskParams& params,
                       const TaskLogCallback& logCb) {
    QTemporaryDir tempDir;
    PreparedFiles pf = prepareInputs(params, tempDir, logCb);
    if (!pf.valid) {
        TaskResult err;
        err.status = PVU_ERR_INVALID_ARG;
        err.summary = pf.errorMsg;
        return err;
    }

    switch (params.op) {
    case OperationType::Copy:
        return runCopy(session, pf, params, logCb);
    case OperationType::Move:
        return runMove(session, pf, params, logCb);
    case OperationType::Tar:
        return runTar(session, pf, params, logCb);
    case OperationType::Md5sum:
        return runMd5sum(session, pf, params, logCb);
    }
    return TaskResult{PVU_ERR_INVALID_ARG, QStringLiteral("未知操作"), {}};
}
