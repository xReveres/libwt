#include "Endpoint.hpp"

namespace libwt
{
using namespace detail;

Stream::Stream(std::shared_ptr<Impl> impl) : impl_(std::move(impl))
{
}
Stream::~Stream() = default;
uint64_t Stream::Id() const
{
    return impl_->id;
}
uint64_t Stream::SessionId() const
{
    return impl_->session_id;
}
bool Stream::IsBidirectional() const
{
    return impl_->bidirectional;
}
bool Stream::IsLocal() const
{
    return impl_->local;
}
StreamStatistics Stream::GetStatistics() const
{
    return impl_->counters.Snapshot();
}
StreamSendResult Stream::Finish()
{
    return Send(nullptr, 0, true);
}

StreamSendResult Stream::Send(const void *data, size_t size, bool fin)
{
    auto &s = *impl_;
    auto result = StreamSendResult::Accepted;
    {
        std::lock_guard<std::recursive_mutex> lock(s.mutex);
        if (!data && size)
            result = StreamSendResult::Error;
        else if (s.closed || !s.handle || !s.send_open)
            result = StreamSendResult::State;
        else if (size > s.queue_limit)
            result = StreamSendResult::Size;
        else if (size > s.queue_limit - s.counters.queued_bytes)
        {
            s.blocked = true;
            result = StreamSendResult::Queue;
        }
        else if (size || fin)
        {
            try
            {
                auto begin = static_cast<const uint8_t *>(data);
                auto buffer = std::make_unique<detail::Endpoint::SendBuffer>(
                    size ? Bytes(begin, begin + size) : Bytes{});
                buffer->stream = impl_;
                buffer->app_bytes = size;
                s.Traffic([&](auto &c) { c.queued_bytes += size; });
                const auto status =
                    s.api->StreamSend(s.handle, &buffer->buffer, size ? 1 : 0,
                                      fin ? QUIC_SEND_FLAG_FIN : QUIC_SEND_FLAG_NONE, buffer.get());
                if (QUIC_FAILED(status))
                {
                    s.Traffic([&](auto &c) { c.queued_bytes -= size; });
                    result = status == QUIC_STATUS_OUT_OF_MEMORY ? StreamSendResult::Queue
                             : status == QUIC_STATUS_INVALID_STATE || status == QUIC_STATUS_ABORTED
                                 ? StreamSendResult::State
                                 : StreamSendResult::Error;
                }
                else
                {
                    buffer.release();
                    s.send_open = !fin;
                }
            }
            catch (...)
            {
                result = StreamSendResult::Error;
            }
        }
    }
    s.Traffic([&](auto &c) { c.RecordSend(result, size); });
    return result;
}

void Stream::Reset(uint32_t error_code)
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    if (impl_->handle && std::exchange(impl_->send_open, false))
        impl_->api->StreamShutdown(impl_->handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT_SEND,
                                   WebTransportErrorToHttp3(error_code));
}

void Stream::StopSending(uint32_t error_code)
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    if (impl_->handle && (impl_->bidirectional || !impl_->local))
        impl_->api->StreamShutdown(impl_->handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT_RECEIVE,
                                   WebTransportErrorToHttp3(error_code));
}

void Stream::SetDataHandler(DataHandler handler)
{
    DataHandler previous;
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    if (impl_->closed)
        return;
    previous = std::exchange(impl_->data_handler, std::move(handler));
    if (impl_->data_handler && impl_->handle && std::exchange(impl_->receive_paused, false))
        impl_->api->StreamReceiveSetEnabled(impl_->handle, TRUE);
}

void Stream::SetEventHandler(EventHandler handler)
{
    EventHandler previous;
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    if (!impl_->closed)
        previous = std::exchange(impl_->event_handler, std::move(handler));
}

void Session::SetStreamHandler(StreamHandler handler)
{
    StreamHandler previous;
    std::lock_guard<std::mutex> lock(impl_->handler_mutex);
    if (!impl_->closed)
        previous = std::exchange(impl_->stream_handler, std::move(handler));
}
StreamPtr Session::OpenBidirectionalStream()
{
    return impl_->open(true);
}
StreamPtr Session::OpenUnidirectionalStream()
{
    return impl_->open(false);
}
} // namespace libwt
