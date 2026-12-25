// SPDX-License-Identifier: MIT
#include <Uefi.h>
#include <IndustryStandard/Usb.h>
#include <Library/BaseCryptLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/UsbFunctionIo.h>
#include "FuxiUsbLogWire.h"

#define NOTIFY_EP 1
#define DATA_EP 2
#define NOTIFY_ADDRESS (0x80 | NOTIFY_EP)
#define TX_ADDRESS (0x80 | DATA_EP)
#define TX_CHUNK_BYTES 2047u  // Each transfer ends with a short USB2 packet.

#pragma pack(1)
typedef struct {
  EFI_USB_CONFIG_DESCRIPTOR Config;
  EFI_USB_INTERFACE_DESCRIPTOR Control;
  UINT8 Functional[19];
  EFI_USB_ENDPOINT_DESCRIPTOR Notify;
  EFI_USB_INTERFACE_DESCRIPTOR Data;
  EFI_USB_ENDPOINT_DESCRIPTOR Out, In;
} CDC_CONFIG;

typedef struct {
  UINT8 Magic[8];
  CHAR8 Tag[FUXI_USB_LOG_TAG_BYTES];
  UINT32 DataBytes, Crc32, Completed, Reserved;
} LOG_FRAME;

typedef struct {
  UINT8 Magic[8];
  UINT64 Bytes;
  UINT8 Digest[FUXI_USB_ROOT_DIGEST_BYTES];
} ROOT_REPLY;
#pragma pack()

STATIC_ASSERT (sizeof (LOG_FRAME) == FUXI_USB_LOG_HEADER_BYTES, "USB log wire header");
STATIC_ASSERT (sizeof (ROOT_REPLY) == FUXI_USB_ROOT_REPLY_BYTES, "USB root reply");

// USB2 CDC ACM with a single function. 1209:0001 is the prototyping identity.
STATIC EFI_USB_DEVICE_DESCRIPTOR mDevice = {18, 1, 0x0200, 2, 2, 0, 64, 0x1209, 1, 0x0100, 1, 2, 3, 1};
STATIC CDC_CONFIG mConfig = {
  {9, 2, sizeof (CDC_CONFIG), 2, 1, 0, 0x80, 250},
  {9, 4, 0, 0, 1, 2, 2, 1, 0},
  {5, 0x24, 0, 0x10, 0x01,  5, 0x24, 1, 0, 1,  4, 0x24, 2, 2,  5, 0x24, 6, 0, 1},
  {7, 5, NOTIFY_ADDRESS, USB_ENDPOINT_INTERRUPT, 16, 9},
  {9, 4, 1, 0, 2, 0x0a, 0, 0, 0},
  {7, 5, DATA_EP, USB_ENDPOINT_BULK, 512, 0},
  {7, 5, TX_ADDRESS, USB_ENDPOINT_BULK, 512, 0}
};
STATIC EFI_USB_ENDPOINT_DESCRIPTOR *mNotifyEp[] = {&mConfig.Notify};
STATIC EFI_USB_ENDPOINT_DESCRIPTOR *mDataEps[] = {&mConfig.Out, &mConfig.In};
STATIC EFI_USB_INTERFACE_INFO mControl = {&mConfig.Control, mNotifyEp};
STATIC EFI_USB_INTERFACE_INFO mData = {&mConfig.Data, mDataEps};
STATIC EFI_USB_INTERFACE_INFO *mInterfaces[] = {&mControl, &mData};
STATIC EFI_USB_CONFIG_INFO mConfigInfo = {&mConfig.Config, mInterfaces};
STATIC EFI_USB_CONFIG_INFO *mConfigs[] = {&mConfigInfo};
STATIC EFI_USB_DEVICE_INFO mDeviceInfo = {&mDevice, mConfigs};

typedef struct {
  EFI_USBFN_IO_PROTOCOL *Usb;
  CONST CHAR8 *Tag;
  UINT8 *Control, *Notify, *Tx, *Chunk;
  UINT8 Coding[7];
  BOOLEAN Configured, Dtr, ReadingCoding, Notifying, Notified, Sending;
} CDC_LOG;

STATIC BOOLEAN mDmaUncertain;
STATIC CONST UINT8 mSerialState[] = {0xa1, 0x20, 0, 0, 0, 0, 2, 0, 3, 0};

STATIC EFI_STATUS
Reply (CDC_LOG *Log, CONST VOID *Data, UINTN Bytes, UINT16 Requested)
{
  UINTN Size = MIN (Bytes, Requested);
  CopyMem (Log->Control, Data, Size);
  return Log->Usb->Transfer (Log->Usb, 0, EfiUsbEndpointDirectionDeviceTx, &Size, Log->Control);
}

STATIC EFI_STATUS
Setup (CDC_LOG *Log, CONST EFI_USB_DEVICE_REQUEST *Req)
{
  UINT8 Type = (UINT8)(Req->Value >> 8), Index = (UINT8)Req->Value;
  UINT8 Zero[2] = {0};
  UINTN Size;
  CONST CHAR16 *Text;
  CHAR16 Tag[FUXI_USB_LOG_TAG_BYTES];
  UINT8 String[2 + 2 * FUXI_USB_LOG_TAG_BYTES];

  if (Req->RequestType == 0x80 && Req->Request == USB_REQ_GET_DESCRIPTOR) {
    if (Type == 1 && Index == 0) return Reply (Log, &mDevice, sizeof (mDevice), Req->Length);
    if (Type == 2 && Index == 0) return Reply (Log, &mConfig, sizeof (mConfig), Req->Length);
    if (Type == 6 && Index == 0) {
      CONST UINT8 Qualifier[] = {10, 6, 0, 2, 2, 2, 0, 64, 1, 0};
      return Reply (Log, Qualifier, sizeof (Qualifier), Req->Length);
    }
    if (Type == 7 && Index == 0) {
      CDC_CONFIG Other;
      CopyMem (&Other, &mConfig, sizeof (Other));
      Other.Config.DescriptorType = 7;
      Other.Out.MaxPacketSize = Other.In.MaxPacketSize = mConfig.In.MaxPacketSize == 512 ? 64 : 512;
      return Reply (Log, &Other, sizeof (Other), Req->Length);
    }
    if (Type == 3) {
      CONST UINT8 Lang[] = {4, 3, 9, 4};
      if (Index == 0) return Reply (Log, Lang, sizeof (Lang), Req->Length);
      if (Index > 3) return EFI_UNSUPPORTED;
      for (Size = 0; Size < ARRAY_SIZE (Tag); Size++) Tag[Size] = (UINT8)Log->Tag[Size];
      Text = Index == 1 ? L"HakiOS" : Index == 3 ? Tag :
        Log->Tag[3] == 'R' ? L"Fuxi RAM input" : L"Fuxi boot log";
      Size = StrLen (Text) * sizeof (CHAR16);
      String[0] = (UINT8)(Size + 2);
      String[1] = 3;
      CopyMem (String + 2, Text, Size);
      return Reply (Log, String, Size + 2, Req->Length);
    }
  }
  if (Req->RequestType == 0 && Req->Request == USB_REQ_SET_CONFIG && !Req->Index &&
      !Req->Length && Req->Value <= 1) {
    Log->Configured = (BOOLEAN)(Req->Value == 1);
    Log->Dtr = Log->Notifying = Log->Notified = Log->Sending = FALSE;
    return EFI_SUCCESS;  // The controller handles the status phase.
  }
  if (Req->RequestType == 0x80 && Req->Request == USB_REQ_GET_CONFIG) {
    UINT8 Active = Log->Configured;
    return Reply (Log, &Active, 1, Req->Length);
  }
  if (Req->Request == USB_REQ_GET_STATUS &&
      (Req->RequestType == 0x80 || Req->RequestType == 0x81 || Req->RequestType == 0x82)) {
    return Reply (Log, Zero, sizeof (Zero), Req->Length);
  }
  if (Req->RequestType == 0x81 && Req->Request == USB_REQ_GET_INTERFACE && Req->Index < 2)
    return Reply (Log, Zero, 1, Req->Length);
  if (Req->RequestType == 1 && Req->Request == USB_REQ_SET_INTERFACE && Req->Index < 2 &&
      !Req->Length && !Req->Value) {
    Log->Notifying = Log->Notified = Log->Sending = FALSE;
    return EFI_SUCCESS;
  }
  if (Req->RequestType == 2 && Req->Request == USB_REQ_CLEAR_FEATURE && !Req->Value && !Req->Length &&
      (Req->Index == NOTIFY_ADDRESS || Req->Index == DATA_EP || Req->Index == TX_ADDRESS)) {
    return Log->Usb->SetEndpointStallState (Log->Usb, (UINT8)(Req->Index & 0x0f),
      (Req->Index & 0x80) ? EfiUsbEndpointDirectionDeviceTx : EfiUsbEndpointDirectionDeviceRx, (BOOLEAN[]){FALSE});
  }
  if (Req->Index == 0 && Req->RequestType == 0x21) {
    if (Req->Request == 0x20 && Req->Length == sizeof (Log->Coding)) {
      Size = sizeof (Log->Coding);
      EFI_STATUS Status = Log->Usb->Transfer (Log->Usb, 0, EfiUsbEndpointDirectionDeviceRx, &Size, Log->Control);
      Log->ReadingCoding = !EFI_ERROR (Status);
      return Status;
    }
    if (Req->Request == 0x22 && !Req->Length) {
      Log->Dtr = (BOOLEAN)((Req->Value & 1) != 0);
      return EFI_SUCCESS;
    }
  }
  if (Req->Index == 0 && Req->RequestType == 0xa1 && Req->Request == 0x21 && Req->Length == sizeof (Log->Coding))
    return Reply (Log, Log->Coding, sizeof (Log->Coding), Req->Length);
  return EFI_UNSUPPORTED;
}

STATIC VOID
ControlEvent (CDC_LOG *Log, EFI_USBFN_MESSAGE Message, CONST EFI_USBFN_MESSAGE_PAYLOAD *Payload)
{
  if (Message == EfiUsbMsgSetupPacket) {
    Log->ReadingCoding = FALSE;
    if (EFI_ERROR (Setup (Log, &Payload->udr))) {
      BOOLEAN Stop = TRUE;
      Log->Usb->SetEndpointStallState (Log->Usb, 0, EfiUsbEndpointDirectionDeviceRx, &Stop);
    }
  } else if (Message == EfiUsbMsgBusEventSpeed) {
    mConfig.In.MaxPacketSize = mConfig.Out.MaxPacketSize = Payload->ubs == UsbBusSpeedHigh ? 512 : 64;
  } else if (Message == EfiUsbMsgEndpointStatusChangedRx && Log->ReadingCoding && Payload->utr.EndpointIndex == 0) {
    if (Payload->utr.TransferStatus == UsbTransferStatusComplete && Payload->utr.BytesTransferred == sizeof (Log->Coding))
      CopyMem (Log->Coding, Log->Control, sizeof (Log->Coding));
    Log->ReadingCoding = FALSE;
  }
}

STATIC EFI_STATUS
TransferLog (CDC_LOG *Log, UINTN TxBytes)
{
  UINT64 Started = GetPerformanceCounter ();
  UINT64 Elapsed, SendAfter = 0;
  EFI_USBFN_MESSAGE Message;
  EFI_USBFN_MESSAGE_PAYLOAD Payload;
  EFI_STATUS Status;
  UINTN Size, Offset = 0, ChunkBytes = 0;

  CopyMem (Log->Notify, mSerialState, sizeof (mSerialState));
  do {
    Elapsed = GetTimeInNanoSecond (GetPerformanceCounter () - Started);
    Size = sizeof (Payload);
    Status = Log->Usb->EventHandler (Log->Usb, &Message, &Size, &Payload);
    if (EFI_ERROR (Status)) return Status;
    ControlEvent (Log, Message, &Payload);
    if (Message == EfiUsbMsgBusEventReset || Message == EfiUsbMsgBusEventDetach) {
      if (Offset != 0 || Log->Sending) return EFI_DEVICE_ERROR;
      Log->Configured = Log->Dtr = Log->ReadingCoding = Log->Notifying = Log->Notified = Log->Sending = FALSE;
    } else if (Message == EfiUsbMsgEndpointStatusChangedTx && Payload.utr.TransferStatus == UsbTransferStatusComplete) {
      if (Log->Notifying && Payload.utr.EndpointIndex == NOTIFY_EP && Payload.utr.Buffer == Log->Notify &&
          Payload.utr.BytesTransferred == sizeof (mSerialState)) {
        Log->Notifying = FALSE;
        Log->Notified = TRUE;
        // Windows can still be configuring the COM receive queue after DTR.
        SendAfter = Elapsed + 250000000;
      } else if (Log->Sending && Payload.utr.EndpointIndex == DATA_EP && Payload.utr.Buffer == Log->Chunk) {
        if (Payload.utr.BytesTransferred != ChunkBytes) return EFI_DEVICE_ERROR;
        Offset += ChunkBytes;
        Log->Sending = FALSE;
        if (Offset == TxBytes) {
          // USB completion is not proof that Windows has saved the frame.
          gBS->Stall (1500000);
          return EFI_SUCCESS;
        }
        SendAfter = Elapsed + 20000000;
      }
    }
    if (Log->Configured && Log->Dtr && !Log->Notifying && !Log->Notified) {
      Size = sizeof (mSerialState);
      Status = Log->Usb->Transfer (Log->Usb, NOTIFY_EP, EfiUsbEndpointDirectionDeviceTx, &Size, Log->Notify);
      if (EFI_ERROR (Status)) return Status;
      Log->Notifying = TRUE;
    }
    if (Log->Configured && Log->Dtr && Log->Notified && !Log->Sending && Elapsed >= SendAfter) {
      ChunkBytes = MIN (TxBytes - Offset, TX_CHUNK_BYTES);
      // A short final packet makes the corresponding usbser read complete.
      if ((ChunkBytes & 63) == 0 && ChunkBytes > 1) ChunkBytes--;
      Size = ChunkBytes;
      CopyMem (Log->Chunk, Log->Tx + Offset, ChunkBytes);
      Status = Log->Usb->Transfer (Log->Usb, DATA_EP, EfiUsbEndpointDirectionDeviceTx, &Size, Log->Chunk);
      if (EFI_ERROR (Status)) return Status;
      Log->Sending = TRUE;
    }
    gBS->Stall (250);
    // Allow the full 4 MiB at the measured paced CDC rate, including Windows enumeration.
  } while (Elapsed < (Offset || Log->Sending ? 90000000000ULL : 28000000000ULL));
  return EFI_TIMEOUT;
}

STATIC EFI_STATUS
TransferRoot (CDC_LOG *Log, UINT8 *Destination, UINTN Bytes, CONST UINT8 *Expected, VOID *Hash)
{
  enum { Negotiating, ReadyPending, Receiving, ResultPending } Phase = Negotiating;
  ROOT_REPLY *ReplyData = (ROOT_REPLY *)Log->Chunk;
  UINT64 Start = GetPerformanceCounter (), Elapsed, LastRx = 0, ReadyAfter = 0;
  UINT64 Limit = (45ULL + Bytes / (4u << 20)) * 1000000000;
  UINTN Size, Offset = 0, Requested = 0;
  EFI_USBFN_MESSAGE Message;
  EFI_USBFN_MESSAGE_PAYLOAD Payload;
  EFI_STATUS Status, Result = EFI_NOT_READY;

  CopyMem (Log->Notify, mSerialState, sizeof (mSerialState));
  do {
    Elapsed = GetTimeInNanoSecond (GetPerformanceCounter () - Start);
    Size = sizeof (Payload);
    Status = Log->Usb->EventHandler (Log->Usb, &Message, &Size, &Payload);
    if (EFI_ERROR (Status)) return Status;
    ControlEvent (Log, Message, &Payload);
    if (Message == EfiUsbMsgBusEventReset || Message == EfiUsbMsgBusEventDetach) {
      if (Phase != Negotiating) return EFI_ABORTED;
      Log->Configured = Log->Dtr = Log->ReadingCoding = Log->Notifying = Log->Notified = FALSE;
    }
    if (Phase != Negotiating && (!Log->Dtr || !Log->Configured || !Log->Notified)) return EFI_ABORTED;
    if (Message == EfiUsbMsgEndpointStatusChangedTx) {
      if (Phase == Negotiating && Log->Notifying && Payload.utr.EndpointIndex == NOTIFY_EP) {
        if (Payload.utr.TransferStatus != UsbTransferStatusComplete || Payload.utr.Buffer != Log->Notify ||
            Payload.utr.BytesTransferred != sizeof (mSerialState)) return EFI_DEVICE_ERROR;
        Log->Notifying = FALSE;
        Log->Notified = TRUE;
        ReadyAfter = Elapsed + 250000000;
      } else if (Payload.utr.EndpointIndex == DATA_EP && (Phase == ReadyPending || Phase == ResultPending)) {
        if (Payload.utr.TransferStatus != UsbTransferStatusComplete || Payload.utr.Buffer != Log->Chunk ||
            Payload.utr.BytesTransferred != sizeof (*ReplyData)) return EFI_DEVICE_ERROR;
        if (Phase == ResultPending) {
          gBS->Stall (1500000);
          return Result;
        }
        Phase = Receiving;
        LastRx = Elapsed;
      }
    } else if (Message == EfiUsbMsgEndpointStatusChangedRx && Payload.utr.EndpointIndex == DATA_EP) {
      Size = Payload.utr.BytesTransferred;
      if (Phase != Receiving || !Requested || Payload.utr.TransferStatus != UsbTransferStatusComplete ||
          Payload.utr.Buffer != Log->Tx || Size > Requested || Size > Bytes - Offset) return EFI_DEVICE_ERROR;
      Requested = 0;
      if (Size) {
        CopyMem (Destination + Offset, Log->Tx, Size);
        if (!Sha256Update (Hash, Destination + Offset, Size)) return EFI_DEVICE_ERROR;
        Offset += Size;
        LastRx = Elapsed;
      }
    }
    if (Phase == Negotiating && Log->Configured && Log->Dtr) {
      if (!Log->Notifying && !Log->Notified) {
        Size = sizeof (mSerialState);
        Status = Log->Usb->Transfer (Log->Usb, NOTIFY_EP, EfiUsbEndpointDirectionDeviceTx, &Size, Log->Notify);
        if (EFI_ERROR (Status)) return Status;
        Log->Notifying = TRUE;
      } else if (Log->Notified && Elapsed >= ReadyAfter) {
        CopyMem (ReplyData->Magic, FUXI_USB_ROOT_READY, sizeof (ReplyData->Magic));
        ReplyData->Bytes = Bytes;
        CopyMem (ReplyData->Digest, Expected, sizeof (ReplyData->Digest));
        Size = sizeof (*ReplyData);
        Status = Log->Usb->Transfer (Log->Usb, DATA_EP, EfiUsbEndpointDirectionDeviceTx, &Size, Log->Chunk);
        if (EFI_ERROR (Status)) return Status;
        Phase = ReadyPending;
      }
    } else if (Phase == Receiving && !Requested) {
      if (Offset == Bytes) {
        if (!Sha256Final (Hash, ReplyData->Digest)) return EFI_DEVICE_ERROR;
        Result = CompareMem (ReplyData->Digest, Expected, sizeof (ReplyData->Digest)) == 0 ?
          EFI_SUCCESS : EFI_SECURITY_VIOLATION;
        CopyMem (ReplyData->Magic, EFI_ERROR (Result) ? FUXI_USB_ROOT_BAD : FUXI_USB_ROOT_OK, sizeof (ReplyData->Magic));
        ReplyData->Bytes = Offset;
        Size = sizeof (*ReplyData);
        Status = Log->Usb->Transfer (Log->Usb, DATA_EP, EfiUsbEndpointDirectionDeviceTx, &Size, Log->Chunk);
        if (EFI_ERROR (Status)) return Status;
        Phase = ResultPending;
      } else {
        // DWC3 rounds an OUT TRB to the packet size. Keep the whole rounded region in the DMA buffer.
        Size = ALIGN_VALUE (MIN (Bytes - Offset, FUXI_USB_ROOT_CHUNK_BYTES), mConfig.Out.MaxPacketSize);
        Requested = Size;
        Status = Log->Usb->Transfer (Log->Usb, DATA_EP, EfiUsbEndpointDirectionDeviceRx, &Size, Log->Tx);
        if (EFI_ERROR (Status) || Size != Requested) return EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR;
      }
    }
    gBS->Stall (250);
  } while (Elapsed < Limit && (Phase <= ReadyPending ? Elapsed < 28000000000ULL :
                               Elapsed - LastRx < 12000000000ULL));
  return EFI_TIMEOUT;
}

STATIC EFI_STATUS EFIAPI
ReceiveRoot (CONST CHAR8 *Tag, VOID *Destination, UINTN Bytes, CONST UINT8 *Expected)
{
  CDC_LOG Log = { .Coding = {0, 0xc2, 1, 0, 0, 0, 8} };
  EFI_STATUS Status, Stop;
  VOID *Hash;

  if (mDmaUncertain) return EFI_NOT_READY;
  if (Tag == NULL || Destination == NULL || Expected == NULL || !Bytes || Bytes > FUXI_USB_ROOT_MAX_BYTES ||
      AsciiStrnLenS (Tag, FUXI_USB_LOG_TAG_BYTES) != FUXI_USB_LOG_TAG_BYTES - 1) return EFI_INVALID_PARAMETER;
  Log.Tag = Tag;
  Status = gBS->LocateProtocol (&gEfiUsbFunctionIoProtocolGuid, NULL, (VOID **)&Log.Usb);
  if (EFI_ERROR (Status)) return Status;
  Hash = AllocatePool (Sha256GetContextSize ());
  if (Hash == NULL) return EFI_OUT_OF_RESOURCES;
  Status = EFI_DEVICE_ERROR;
  if (!Sha256Init (Hash)) goto Free;
  if (EFI_ERROR (Status = Log.Usb->AllocateTransferBuffer (Log.Usb, 4096, (VOID **)&Log.Control))) goto Free;
  if (EFI_ERROR (Status = Log.Usb->AllocateTransferBuffer (Log.Usb, 4096, (VOID **)&Log.Notify))) goto Free;
  if (EFI_ERROR (Status = Log.Usb->AllocateTransferBuffer (Log.Usb, sizeof (ROOT_REPLY), (VOID **)&Log.Chunk))) goto Free;
  if (EFI_ERROR (Status = Log.Usb->AllocateTransferBuffer (Log.Usb, FUXI_USB_ROOT_CHUNK_BYTES, (VOID **)&Log.Tx))) goto Free;

  mConfig.In.MaxPacketSize = mConfig.Out.MaxPacketSize = 512;
  Status = Log.Usb->StartController (Log.Usb);
  if (!EFI_ERROR (Status)) Status = Log.Usb->ConfigureEnableEndpoints (Log.Usb, &mDeviceInfo);
  if (!EFI_ERROR (Status)) Status = TransferRoot (&Log, Destination, Bytes, Expected, Hash);
  Stop = Log.Usb->StopController (Log.Usb);
  DEBUG ((DEBUG_ERROR, "FUXI USB ROOT: receive %r; stop %r\n", Status, Stop));
  if (EFI_ERROR (Stop)) {
    // A failed halt leaves DMA allocations reserved and prohibits restarting this controller.
    mDmaUncertain = TRUE;
    FreePool (Hash);
    return Stop;
  }
Free:
  if (Log.Tx != NULL) Log.Usb->FreeTransferBuffer (Log.Usb, Log.Tx);
  if (Log.Chunk != NULL) Log.Usb->FreeTransferBuffer (Log.Usb, Log.Chunk);
  if (Log.Notify != NULL) Log.Usb->FreeTransferBuffer (Log.Usb, Log.Notify);
  if (Log.Control != NULL) Log.Usb->FreeTransferBuffer (Log.Usb, Log.Control);
  FreePool (Hash);
  return Status;
}

STATIC EFI_STATUS EFIAPI
SendLog (CONST CHAR8 *Tag, CONST VOID *Data, UINTN Bytes, UINT32 Completed)
{
  CDC_LOG Log = { .Coding = {0, 0xc2, 1, 0, 0, 0, 8} }; // 115200 8N1
  LOG_FRAME *Frame;
  EFI_STATUS Status, Stop;
  UINTN TxBytes;

  if (mDmaUncertain) return EFI_NOT_READY;
  if (Tag == NULL || Data == NULL || !Bytes || Bytes > FUXI_USB_LOG_MAX_BYTES || Completed > 1 ||
      AsciiStrnLenS (Tag, FUXI_USB_LOG_TAG_BYTES) != FUXI_USB_LOG_TAG_BYTES - 1) return EFI_INVALID_PARAMETER;
  Log.Tag = Tag;
  TxBytes = sizeof (*Frame) + Bytes;
  if ((TxBytes & 63) == 0) TxBytes++; // End with a short packet at both USB2 speeds.
  Status = gBS->LocateProtocol (&gEfiUsbFunctionIoProtocolGuid, NULL, (VOID **)&Log.Usb);
  if (EFI_ERROR (Status)) return Status;
  if (EFI_ERROR (Status = Log.Usb->AllocateTransferBuffer (Log.Usb, 4096, (VOID **)&Log.Control))) goto Free;
  if (EFI_ERROR (Status = Log.Usb->AllocateTransferBuffer (Log.Usb, 4096, (VOID **)&Log.Notify))) goto Free;
  if (EFI_ERROR (Status = Log.Usb->AllocateTransferBuffer (Log.Usb, TxBytes, (VOID **)&Log.Tx))) goto Free;
  if (EFI_ERROR (Status = Log.Usb->AllocateTransferBuffer (Log.Usb, TX_CHUNK_BYTES, (VOID **)&Log.Chunk))) goto Free;
  Frame = (LOG_FRAME *)Log.Tx;
  CopyMem (Frame->Magic, FUXI_USB_LOG_MAGIC, sizeof (Frame->Magic));
  CopyMem (Frame->Tag, Tag, sizeof (Frame->Tag));
  Frame->DataBytes = (UINT32)Bytes;
  Frame->Completed = Completed;
  Frame->Reserved = 0;
  Status = gBS->CalculateCrc32 ((VOID *)Data, Bytes, &Frame->Crc32);
  if (EFI_ERROR (Status)) goto Free;
  CopyMem (Log.Tx + sizeof (*Frame), Data, Bytes);
  if (TxBytes != sizeof (*Frame) + Bytes) Log.Tx[TxBytes - 1] = 0;
  mConfig.In.MaxPacketSize = mConfig.Out.MaxPacketSize = 512;
  Status = Log.Usb->StartController (Log.Usb);
  if (EFI_ERROR (Status)) goto Free;
  Status = Log.Usb->ConfigureEnableEndpoints (Log.Usb, &mDeviceInfo);
  if (!EFI_ERROR (Status)) Status = TransferLog (&Log, TxBytes);
  Stop = Log.Usb->StopController (Log.Usb);
  DEBUG ((DEBUG_ERROR, "FUXI USB LOG: send %r; stop %r\n", Status, Stop));
  if (EFI_ERROR (Stop)) {
    mDmaUncertain = TRUE;
    return Stop; // Retain all DMA allocations until whole-device reset.
  }
Free:
  if (Log.Chunk != NULL) Log.Usb->FreeTransferBuffer (Log.Usb, Log.Chunk);
  if (Log.Tx != NULL) Log.Usb->FreeTransferBuffer (Log.Usb, Log.Tx);
  if (Log.Notify != NULL) Log.Usb->FreeTransferBuffer (Log.Usb, Log.Notify);
  if (Log.Control != NULL) Log.Usb->FreeTransferBuffer (Log.Usb, Log.Control);
  return Status;
}

STATIC EFI_GUID mGuid = FUXI_USB_LOG_GUID;
STATIC struct {
  EFI_STATUS (EFIAPI *Send)(CONST CHAR8 *, CONST VOID *, UINTN, UINT32);
  EFI_STATUS (EFIAPI *Receive)(CONST CHAR8 *, VOID *, UINTN, CONST UINT8 *);
} mLog = {SendLog, ReceiveRoot};

EFI_STATUS EFIAPI
FuxiUsbLogEntry (EFI_HANDLE Image, EFI_SYSTEM_TABLE *SystemTable)
{
  return gBS->InstallProtocolInterface (&Image, &mGuid, EFI_NATIVE_INTERFACE, &mLog);
}
