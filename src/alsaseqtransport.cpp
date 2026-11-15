#include "alsaseqtransport.h"

#include "sysexassembler.h"

#include <QCoreApplication>
#include <QHash>
#include <QSocketNotifier>

#include <QtDebug>

#include <alsa/asoundlib.h>

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <vector>

// 'static' rather than an anonymous namespace: QList::indexOf() finds this
// operator through argument-dependent lookup, which only searches the
// namespace of snd_seq_addr_t (the global one). A function in an anonymous
// namespace is not found that way, and the build fails.
// NOLINTNEXTLINE(misc-use-anonymous-namespace)
static bool operator==(const snd_seq_addr_t &lhs, const snd_seq_addr_t &rhs)
{
    return lhs.client == rhs.client && lhs.port == rhs.port;
}

namespace lpd8 {

namespace {

QString idOf(const snd_seq_addr_t &addr)
{
    return QStringLiteral("%1:%2").arg(QString::number(addr.client), QString::number(addr.port));
}

// How many events readEvents() handles before it returns to the event loop.
// Any local client can send to the application's port: without a limit, a
// client that sends as fast as we read (or answers each message with a new
// one) would keep readEvents() looping, and the window would freeze.
constexpr int max_events_per_read = 256;

// Whether the payload of 'ev' can be read. Any local client can send any
// event to the application's port, without a subscription, and the kernel
// only checks the length type of a variable-length payload:
// - VARIABLE: the bytes travel with the event, and ext.ptr points into
//   alsa-lib's input buffer, in this process.
// - VARUSR ('user variable length'): the kernel passes ext.ptr on
//   unchanged, so it points into the memory of the process that *sent*
//   the event, at an address of its choice. Reading it crashes, or reads
//   this process's memory where the sender chose. Never read it.
bool hasReadablePayload(const snd_seq_event_t &ev)
{
    switch (ev.flags & SND_SEQ_EVENT_LENGTH_MASK) {
    case SND_SEQ_EVENT_LENGTH_FIXED:
        return true;
    case SND_SEQ_EVENT_LENGTH_VARIABLE:
        return ev.data.ext.ptr != nullptr || ev.data.ext.len == 0;
    default: // SND_SEQ_EVENT_LENGTH_VARUSR, or a value that doesn't exist
        return false;
    }
}

} // namespace

struct AlsaSeqTransport::Private
{
    explicit Private(AlsaSeqTransport *transport)
        : q(transport)
    { }

    // Closes the sequencer handle. As a unique_ptr deleter, it runs when the
    // transport is destroyed, and also when the constructor throws after the
    // handle was opened: members that are already constructed are destroyed
    // then, while the destructor of a partly constructed object never runs.
    struct SequencerCloser
    {
        void operator()(snd_seq_t *handle) const
        {
            if (snd_seq_close(handle) < 0) {
                qWarning() << "Failed closing sequencer";
            }
        }
    };

    snd_seq_t *handle() const { return seq.get(); }
    snd_seq_addr_t ownAddr() const
    {
        // ALSA client ids are below 256 (SND_SEQ_MAX_CLIENTS is 192)
        return {.client = static_cast<unsigned char>(snd_seq_client_id(handle())), .port = port};
    }

    // What one event means for the transport: a SysEx piece, or a port or
    // subscription announcement. Emits the transport's signals (Qt signals
    // are public), through 'q'.
    void handle(const snd_seq_event_t &ev);
    // The announcements that a listed port, or a client of one, changed.
    void portChanged(const snd_seq_addr_t &addr);
    void clientChanged(int client);
    bool acceptAddress(const snd_seq_addr_t &addr) const;
    // What the user sees: the port's name, after its client's if needed.
    QString displayName(const snd_seq_addr_t &addr) const;
    MidiPort::Directions connection(const snd_seq_addr_t &addr) const;
    void listPorts();
    void disconnectAll() const;

    AlsaSeqTransport *q; // the transport, whose signals handle() emits
    std::unique_ptr<snd_seq_t, SequencerCloser> seq;
    unsigned char port{0}; // only read after the constructor has set it

    // Watch the sequencer's file descriptors. Declared *after* seq on
    // purpose: members are destroyed in the reverse order of their
    // declaration, so the notifiers go before the handle closes their file
    // descriptors, in the destructor and on every throw path of the
    // constructor. As QObject children they would only be deleted by
    // ~QObject, after seq: watching closed descriptors whose numbers can
    // be reused in the meantime. Having no parent, they would not follow
    // a moveToThread(): they would have to be moved one by one.
    std::vector<std::unique_ptr<QSocketNotifier>> notifiers;

    // The ports listed, in the order they appeared.
    QList<snd_seq_addr_t> addrs;
    // Feeds a SysEx piece from 'source' to its assembler (see below).
    SysexAssembler::Result feedSysex(const QString &source, QByteArrayView bytes);

    // One assembler per source: the bytes of two sources must never be
    // mixed. Only sources with an unfinished message have one, and at most
    // max_unfinished_sources: a source is a port, and any client can create
    // up to 254 ports, so a map with one assembler per source ever seen,
    // each holding up to 4 KB of a message that never ends, grew to the
    // attacker's liking. 'lastFed' orders them, to evict the least
    // recently fed when the map is full.
    struct Source
    {
        SysexAssembler assembler{SysexAssembler::default_max_size};
        quint64 lastFed{0};
    };
    QHash<QString, Source> assemblers;
    quint64 feeds{0};
};

AlsaSeqTransport::AlsaSeqTransport(QObject *parent)
    : MidiTransport(parent)
    , d(std::make_unique<Private>(this))
{
    qDebug() << "Opening MIDI sequencer";

    snd_seq_t *seq = nullptr;
    if (snd_seq_open(&seq, "default", SND_SEQ_OPEN_DUPLEX, 0) < 0) {
        throw std::runtime_error("Failed opening sequencer");
    }
    // From here on, d->seq owns the handle: any later throw closes it.
    d->seq.reset(seq);

    // Poll the sequencer's file descriptors from the Qt event loop. The
    // array is only needed while setting up the notifiers.

    const int count = snd_seq_poll_descriptors_count(d->handle(), POLLIN);
    std::vector<pollfd> pfds(static_cast<std::size_t>(count));
    const int filled = snd_seq_poll_descriptors(
            d->handle(), pfds.data(), static_cast<unsigned int>(pfds.size()), POLLIN);
    pfds.resize(static_cast<std::size_t>(filled));

    for (const pollfd &pfd : pfds) {
        qDebug() << "Enabling MIDI poll descriptor" << pfd.fd;
        auto notifier = std::make_unique<QSocketNotifier>(pfd.fd, QSocketNotifier::Read);
        QSocketNotifier *n = notifier.get();
        d->notifiers.push_back(std::move(notifier));
        // Context 'n': if the notifier is destroyed first (the transport is
        // deleted before the application quits), the connection goes with it.
        connect(QCoreApplication::instance(),
                &QCoreApplication::aboutToQuit,
                n,
                [fd = pfd.fd, n]() {
                    qDebug() << "Disabling MIDI poll descriptor" << fd;
                    n->setEnabled(false);
                });
        connect(n, &QSocketNotifier::activated, this, &AlsaSeqTransport::readEvents);
    }

    if (snd_seq_set_client_name(d->handle(), qPrintable(QCoreApplication::applicationName())) < 0) {
        throw std::runtime_error("Failed setting sequencer name");
    }

    const int res = snd_seq_create_simple_port(d->handle(),
                                               qPrintable(QCoreApplication::applicationName()),
                                               SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_WRITE
                                                       | SND_SEQ_PORT_CAP_SUBS_READ
                                                       | SND_SEQ_PORT_CAP_SUBS_WRITE,
                                               SND_SEQ_PORT_TYPE_APPLICATION);
    if (res < 0) {
        throw std::runtime_error("Failed setting sequencer port");
    }
    d->port = static_cast<unsigned char>(res);

    // Connect to announce port: ports and subscriptions coming and going.

    if (snd_seq_connect_from(
                d->handle(), d->port, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE)
        < 0) {
        throw std::runtime_error("Cannot connect to announce port");
    }

    d->listPorts();
}

AlsaSeqTransport::~AlsaSeqTransport()
{
    // d then closes the notifiers, and the handle.
    qDebug() << "Closing MIDI sequencer";
    if (snd_seq_delete_simple_port(d->handle(), d->port) < 0) {
        qWarning() << "Failed deleting sequencer port";
    }
}

QString AlsaSeqTransport::ownPortId() const
{
    return idOf(d->ownAddr());
}

qsizetype AlsaSeqTransport::bufferedSysexBytes() const
{
    return std::ranges::fold_left(
            d->assemblers, qsizetype{0}, [](qsizetype total, const Private::Source &source) {
                return total + source.assembler.buffered();
            });
}

bool AlsaSeqTransport::Private::acceptAddress(const snd_seq_addr_t &addr) const
{
    // Not the application itself, nor the system client (timer, announce).
    if (addr.client == ownAddr().client || addr.client == SND_SEQ_CLIENT_SYSTEM) {
        return false;
    }
    snd_seq_port_info_t *pinfo = nullptr;
    snd_seq_port_info_alloca(&pinfo);
    if (snd_seq_get_any_port_info(handle(), addr.client, addr.port, pinfo) < 0) {
        return false;
    }
    // connectTo() subscribes to the port both ways, which the kernel only
    // allows with the SUBS capabilities: READ and WRITE alone mean that a
    // client may send to the port directly, not that it may connect.
    // PipeWire's two ports, both named 'input', are such ports: listed
    // without them, they could be picked, and the connection failed.
    constexpr unsigned int wanted = SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_WRITE
            | SND_SEQ_PORT_CAP_SUBS_READ | SND_SEQ_PORT_CAP_SUBS_WRITE;
    const unsigned int caps = snd_seq_port_info_get_capability(pinfo);
    return (caps & SND_SEQ_PORT_CAP_NO_EXPORT) == 0 && (caps & wanted) == wanted;
}

QString AlsaSeqTransport::Private::displayName(const snd_seq_addr_t &addr) const
{
    snd_seq_port_info_t *pinfo = nullptr;
    snd_seq_port_info_alloca(&pinfo);
    if (snd_seq_get_any_port_info(handle(), addr.client, addr.port, pinfo) < 0) {
        return {};
    }
    // Not const: returned, it is moved.
    QString portName = QString::fromUtf8(snd_seq_port_info_get_name(pinfo));

    snd_seq_client_info_t *cinfo = nullptr;
    snd_seq_client_info_alloca(&cinfo);
    if (snd_seq_get_any_client_info(handle(), addr.client, cinfo) < 0) {
        return portName;
    }
    const QString clientName = QString::fromUtf8(snd_seq_client_info_get_name(cinfo));

    // A port name alone can be ambiguous: two clients may have ports of the
    // same name ('input'), or names that say nothing of the program that
    // owns them. The client name says it. Most devices already start their
    // port names with it ('LPD8' and 'LPD8 MIDI 1'): those are shown as
    // they are, rather than as 'LPD8: LPD8 MIDI 1'.
    if (clientName.isEmpty() || portName.startsWith(clientName)) {
        return portName;
    }
    return clientName + QStringLiteral(": ") + portName;
}

void AlsaSeqTransport::Private::listPorts()
{
    // The clients and ports already there. Later ones come as announcements.
    snd_seq_client_info_t *cinfo = nullptr;
    snd_seq_client_info_alloca(&cinfo);

    snd_seq_port_info_t *pinfo = nullptr;
    snd_seq_port_info_alloca(&pinfo);

    snd_seq_client_info_set_client(cinfo, -1);
    while (snd_seq_query_next_client(handle(), cinfo) >= 0) {
        snd_seq_port_info_set_client(pinfo, snd_seq_client_info_get_client(cinfo));
        snd_seq_port_info_set_port(pinfo, -1);
        while (snd_seq_query_next_port(handle(), pinfo) >= 0) {
            const snd_seq_addr_t addr = *snd_seq_port_info_get_addr(pinfo);
            if (acceptAddress(addr)) {
                addrs.append(addr);
            }
        }
    }
}

MidiPort::Directions AlsaSeqTransport::Private::connection(const snd_seq_addr_t &addr) const
{
    MidiPort::Directions ret = MidiPort::Disconnected;

    const snd_seq_addr_t own = ownAddr();

    snd_seq_port_subscribe_t *subs = nullptr;
    snd_seq_port_subscribe_alloca(&subs);

    snd_seq_port_subscribe_set_sender(subs, &own);
    snd_seq_port_subscribe_set_dest(subs, &addr);
    if (snd_seq_get_port_subscription(handle(), subs) == 0) {
        ret |= MidiPort::To;
    }

    snd_seq_port_subscribe_set_sender(subs, &addr);
    snd_seq_port_subscribe_set_dest(subs, &own);
    if (snd_seq_get_port_subscription(handle(), subs) == 0) {
        ret |= MidiPort::From;
    }

    return ret;
}

QList<MidiPort> AlsaSeqTransport::ports() const
{
    QList<MidiPort> result;
    for (const snd_seq_addr_t &addr : d->addrs) {
        result.append(MidiPort{
                .id = idOf(addr), .name = d->displayName(addr), .connection = d->connection(addr)});
    }
    return result;
}

void AlsaSeqTransport::Private::disconnectAll() const
{
    const snd_seq_addr_t own = ownAddr();

    snd_seq_query_subscribe_t *subs = nullptr;
    snd_seq_query_subscribe_alloca(&subs);
    snd_seq_query_subscribe_set_root(subs, &own);

    // Both directions. The announce subscription is not one of the
    // application's connections: it stays.
    for (const auto type : {SND_SEQ_QUERY_SUBS_READ, SND_SEQ_QUERY_SUBS_WRITE}) {
        snd_seq_query_subscribe_set_index(subs, 0);
        snd_seq_query_subscribe_set_type(subs, type);
        while (snd_seq_query_port_subscribers(handle(), subs) >= 0) {
            const snd_seq_addr_t addr = *snd_seq_query_subscribe_get_addr(subs);
            const bool announce = addr.client == SND_SEQ_CLIENT_SYSTEM
                    && addr.port == SND_SEQ_PORT_SYSTEM_ANNOUNCE;
            int res = -1;
            if (!announce) {
                res = type == SND_SEQ_QUERY_SUBS_READ
                        ? snd_seq_disconnect_to(handle(), port, addr.client, addr.port)
                        : snd_seq_disconnect_from(handle(), port, addr.client, addr.port);
            }
            if (res < 0) {
                // Not removed: the next subscriber is at the next index.
                // Removed: the next one has moved to this index.
                snd_seq_query_subscribe_set_index(subs,
                                                  snd_seq_query_subscribe_get_index(subs) + 1);
            }
        }
    }
}

bool AlsaSeqTransport::connectTo(const QString &portId)
{
    const auto it = std::ranges::find(d->addrs, portId, idOf);
    if (it == d->addrs.end()) {
        return false;
    }
    const snd_seq_addr_t addr = *it;
    d->disconnectAll();
    const bool ok = snd_seq_connect_from(d->handle(), d->port, addr.client, addr.port) >= 0
            && snd_seq_connect_to(d->handle(), d->port, addr.client, addr.port) >= 0;
    if (!ok) {
        qWarning() << "Failed to connect to" << portId;
    }
    // Now, not only when the announcement arrives: the window follows at
    // once.
    emit connectionChanged();
    return ok;
}

void AlsaSeqTransport::disconnectAll()
{
    d->disconnectAll();
    emit connectionChanged();
}

void AlsaSeqTransport::readEvents()
{
    for (int count = 0; snd_seq_event_input_pending(d->handle(), 1) > 0; ++count) {
        if (count == max_events_per_read) {
            // Come back in a later turn of the event loop, after the rest
            // of the application. Explicitly: the remaining events may
            // already be in alsa-lib's buffer rather than the kernel's, and
            // then the socket notifier would not fire again for them.
            QMetaObject::invokeMethod(this, &AlsaSeqTransport::readEvents, Qt::QueuedConnection);
            return;
        }
        snd_seq_event_t *ev = nullptr;
        const int res = snd_seq_event_input(d->handle(), &ev);
        if (res == -ENOSPC) {
            // The input buffer overflowed and events were lost. ALSA has
            // reset the buffer, so keep reading what came after.
            qWarning() << "MIDI input overrun: some events were lost";
            continue;
        }
        if (res < 0 || ev == nullptr) {
            // -EAGAIN (nothing left after all) or a real error: 'ev' was not
            // set, so there is nothing to handle.
            if (res != -EAGAIN) {
                qWarning() << "Failed reading a MIDI event:" << snd_strerror(res);
            }
            return;
        }

        if (!hasReadablePayload(*ev)) {
            qWarning() << "Ignoring a MIDI event with a foreign payload from client"
                       << ev->source.client;
            continue;
        }
        d->handle(*ev);
    }
}

void AlsaSeqTransport::Private::portChanged(const snd_seq_addr_t &addr)
{
    // Renamed, maybe, or its capabilities changed: it may now be listed, or
    // no longer.
    const bool listed = addrs.contains(addr);
    const bool accepted = acceptAddress(addr);
    if (accepted && !listed) {
        addrs.append(addr);
    } else if (!accepted && listed) {
        addrs.removeAll(addr);
        assemblers.remove(idOf(addr));
    }
    if (listed || accepted) {
        emit q->portsChanged();
    }
}

void AlsaSeqTransport::Private::clientChanged(int client)
{
    // Renamed, maybe: the names of its ports include the client's.
    if (std::ranges::any_of(
                addrs, [client](const snd_seq_addr_t &addr) { return addr.client == client; })) {
        emit q->portsChanged();
    }
}

void AlsaSeqTransport::Private::handle(const snd_seq_event_t &ev)
{
    // Port and subscription announcements come from the system client.
    // Any other client can send events of the same types to our port, but
    // the kernel writes the sender's client id itself, so a forged one is
    // recognized here. Nothing else in an event is to be trusted: the
    // source port, the type and the content are the sender's choice.
    if (ev.type != SND_SEQ_EVENT_SYSEX && ev.source.client != SND_SEQ_CLIENT_SYSTEM) {
        return;
    }
    switch (ev.type) {
    case SND_SEQ_EVENT_SYSEX: {
        // A variable-length payload: readEvents() checked that it is in
        // alsa-lib's buffer (hasReadablePayload()). It is only valid until
        // the next input: it is copied by the assembler, or into the
        // messages it returns. A SysEx event of a fixed length has no
        // bytes to read.
        if ((ev.flags & SND_SEQ_EVENT_LENGTH_MASK) != SND_SEQ_EVENT_LENGTH_VARIABLE) {
            break;
        }
        const QString source = idOf(ev.source);
        const QByteArrayView bytes(static_cast<const char *>(ev.data.ext.ptr),
                                   static_cast<qsizetype>(ev.data.ext.len));
        const SysexAssembler::Result result = feedSysex(source, bytes);
        if (result.tooLongReported) {
            qWarning() << "Ignoring a SysEx message from" << source << "longer than"
                       << SysexAssembler::default_max_size << "bytes";
        }
        for (const QByteArray &message : result.messages) {
            emit q->sysexReceived(message, source);
        }
        break;
    }
    case SND_SEQ_EVENT_PORT_START:
        if (!addrs.contains(ev.data.addr) && acceptAddress(ev.data.addr)) {
            addrs.append(ev.data.addr);
            emit q->portsChanged();
        }
        break;
    case SND_SEQ_EVENT_PORT_EXIT:
        if (addrs.removeAll(ev.data.addr) > 0) {
            assemblers.remove(idOf(ev.data.addr));
            emit q->portsChanged();
            // Its connections are gone with it.
            emit q->connectionChanged();
        }
        break;
    case SND_SEQ_EVENT_PORT_CHANGE:
        portChanged(ev.data.addr);
        break;
    case SND_SEQ_EVENT_CLIENT_CHANGE:
        clientChanged(ev.data.addr.client);
        break;
    case SND_SEQ_EVENT_PORT_SUBSCRIBED:
    case SND_SEQ_EVENT_PORT_UNSUBSCRIBED: {
        const snd_seq_addr_t own = ownAddr();
        if (ev.data.connect.sender == own || ev.data.connect.dest == own) {
            emit q->connectionChanged();
        }
        break;
    }
    default:
        break;
    }
}

SysexAssembler::Result AlsaSeqTransport::Private::feedSysex(const QString &source,
                                                            QByteArrayView bytes)
{
    auto it = assemblers.find(source);
    if (it == assemblers.end()) {
        // Nothing unfinished from this source. An idle assembler ignores
        // everything until an F0, so without one there is nothing to do.
        if (!bytes.contains('\xf0')) {
            return {};
        }
        if (assemblers.size() >= max_unfinished_sources) {
            // Full: the least recently fed message goes. A real device
            // sends its message in quick succession, so it is not that one,
            // unless a flood is going on, which would disturb it anyway.
            auto oldest = assemblers.begin();
            for (auto i = assemblers.begin(); i != assemblers.end(); ++i) {
                if (i->lastFed < oldest->lastFed) {
                    oldest = i;
                }
            }
            // Silently: under a flood, a warning per event would flood the
            // log too.
            assemblers.erase(oldest);
        }
        it = assemblers.insert(source, Source{});
    }
    it->lastFed = ++feeds;
    SysexAssembler::Result result = it->assembler.feed(bytes);
    if (it->assembler.buffered() == 0) {
        // Idle again (or skipping the rest of a message too long, which a
        // new assembler skips too): nothing to keep.
        assemblers.erase(it);
    }
    return result;
}

bool AlsaSeqTransport::sendCheckedSysex(QByteArrayView message)
{
    // snd_seq_event_output_direct() sends a variable-length event from a
    // temporary buffer, not through the client's output buffer, so the
    // output buffer size is not its limit. The receiving client's input
    // buffer is, and alsaseqtransport_test checks that a message of
    // max_sysex_size gets through whole. The cap keeps what is sent within
    // what SysexAssembler accepts on the other side.
    if (message.size() > max_sysex_size) {
        qWarning() << "Not sending a SysEx message of" << message.size() << "bytes";
        return false;
    }
    // snd_seq_ev_set_sysex() takes a non-const pointer, but ALSA only reads
    // the data: a copy keeps the const promise without a const_cast.
    QByteArray copy = message.toByteArray();

    snd_seq_event_t ev;
    snd_seq_ev_clear(&ev);
    snd_seq_ev_set_source(&ev, d->port);
    snd_seq_ev_set_subs(&ev);
    snd_seq_ev_set_direct(&ev);
    // The ALSA macro clears a flag with '&= ~MASK' on an unsigned char,
    // which GCC reports as a sign conversion. The warning is about the
    // macro's code, not ours, so it is silenced for this line only.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
    snd_seq_ev_set_sysex(&ev, static_cast<unsigned int>(copy.size()), copy.data());
#pragma GCC diagnostic pop

    const int ret = snd_seq_event_output_direct(d->handle(), &ev);
    if (ret < 0) {
        qWarning() << "Failed to send sysex:" << snd_strerror(ret);
        return false;
    }
    return true;
}

} // namespace lpd8
