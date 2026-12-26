#include "ncm_host_peer.hpp"
#include <utility>

ncm_host_peer::ncm_host_peer(usb::test::device* dev)
    : dev_(dev)
{}

bool ncm_host_peer::queue_datagram(std::span<const uint8_t> datagram)
{
    if (tx_ == nullptr)
    {
        const std::span<uint8_t> buffer{c2usb::std_layout_cast<uint8_t*>(tx_buffer_.data()),
                                        sizeof(tx_buffer_)};
        tx_ = &usb::cdc::ncm::tx_ntb<16>::create(buffer, {uint16_t(buffer.size()), 0},
                                                 tx_sequence_++);
    }
    return tx_->append_datagram(datagram.begin(), datagram.end());
}

std::span<uint8_t> ncm_host_peer::take_ntb()
{
    if ((tx_ == nullptr) or tx_->empty())
    {
        return {};
    }
    // sealing ends the object
    const auto size = std::exchange(tx_, nullptr)->seal().size();
    return {c2usb::std_layout_cast<uint8_t*>(tx_buffer_.data()), size};
}

int ncm_host_peer::transmit()
{
    auto ntb = take_ntb();
    if (ntb.empty())
    {
        return -EINVAL;
    }
    return transmit_ntb(ntb);
}

int ncm_host_peer::transmit_malformed(std::span<const uint8_t> datagram)
{
    if (not queue_datagram(datagram))
    {
        return -ENOSPC;
    }
    auto ntb = take_ntb();
    if (ntb.empty())
    {
        return -EINVAL;
    }
    ntb[0] ^= 0xff;
    return transmit_ntb(ntb);
}

int ncm_host_peer::transmit_ntb(std::span<const uint8_t> ntb)
{
    auto* endpoint = dev_->ep_out[0x02].desc;
    if (endpoint == nullptr)
    {
        return -ENODEV;
    }

    const size_t max_packet_size = USB_MPS_EP_SIZE(endpoint->wMaxPacketSize);
    if (max_packet_size == 0)
    {
        return -EINVAL;
    }

    for (size_t offset = 0; offset < ntb.size();)
    {
        const size_t chunk_size = std::min(max_packet_size, ntb.size() - offset);
        size_t transferred{};
        int err =
            usb::test::bulk_transfer(dev_, 0x02, ntb.subspan(offset, chunk_size), transferred);
        if ((err != 0) or (transferred != chunk_size))
        {
            return err != 0 ? err : -EIO;
        }
        offset += chunk_size;
    }
    return 0;
}

int ncm_host_peer::receive(std::span<std::span<const uint8_t>> datagrams, size_t& datagram_count,
                           std::chrono::milliseconds timeout, size_t* ntb_size)
{
    const std::span<uint8_t> buffer{c2usb::std_layout_cast<uint8_t*>(rx_buffer_.data()),
                                    sizeof(rx_buffer_)};
    size_t transferred{};
    int err = usb::test::bulk_transfer(dev_, 0x82, buffer, transferred, timeout);
    if (err != 0)
    {
        return err;
    }
    if ((transferred == 0) or (transferred > buffer.size()))
    {
        return -EBADMSG;
    }
    if (ntb_size != nullptr)
    {
        *ntb_size = transferred;
    }

    auto* ntb = usb::cdc::ncm::rx_ntb<16>::open(buffer.first(transferred));
    if (ntb == nullptr)
    {
        return -EBADMSG;
    }

    datagram_count = 0;
    for (; ntb != nullptr; ntb = ntb->next())
    {
        if (datagram_count == datagrams.size())
        {
            return -ENOSPC;
        }
        datagrams[datagram_count++] = ntb->datagram();
    }
    return datagram_count == 0 ? -EBADMSG : 0;
}

int ncm_host_peer::receive_notification(std::span<uint8_t> data, size_t& transferred,
                                        std::chrono::milliseconds timeout)
{
    return usb::test::bulk_transfer(dev_, 0x81, data, transferred, timeout);
}
