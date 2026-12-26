#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <usb/class/cdc_ncm_ntb.hpp>
#include <usb_host.hpp>

class ncm_host_peer
{
  public:
    explicit ncm_host_peer(usb::test::device* dev);

    bool queue_datagram(std::span<const uint8_t> datagram);
    int transmit();
    int transmit_malformed(std::span<const uint8_t> datagram);
    /// @brief Sends an NTB assembled by the caller, as it is.
    int transmit_raw(std::span<const uint8_t> ntb) { return transmit_ntb(ntb); }
    int receive(std::span<std::span<const uint8_t>> datagrams, size_t& datagram_count,
                std::chrono::milliseconds timeout = std::chrono::milliseconds(3000),
                size_t* ntb_size = nullptr);
    int receive_notification(std::span<uint8_t> data, size_t& transferred,
                             std::chrono::milliseconds timeout = std::chrono::milliseconds(3000));

  private:
    int transmit_ntb(std::span<const uint8_t> ntb);
    /// @brief Completes the NTB of the queued datagrams, valid until the next one is queued.
    std::span<uint8_t> take_ntb();

    static constexpr size_t NTB_WORD_COUNT = 512;
    usb::test::device* dev_;
    std::array<uint32_t, NTB_WORD_COUNT> tx_buffer_{};
    std::array<uint32_t, NTB_WORD_COUNT> rx_buffer_{};
    usb::cdc::ncm::tx_ntb<16>* tx_{}; // in the tx_buffer_, nullptr if there's none to queue into
    uint16_t tx_sequence_{};
};
