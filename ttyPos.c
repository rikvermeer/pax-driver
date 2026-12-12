#include "ttyPos.h"

#define DRV_VERSION	"316"
#define VERSION_DATE    "2026.02.04_01"
#define MAX_RETRY_S	5
#define DRV_NAME	"ttyPos"

static struct tty_pos *pdx_table[POS_TTY_MINORS];
static DEFINE_MUTEX(pdx_table_lock);

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
static struct tty_port	pos_port[POS_TTY_MINORS];
#endif

#define PAX_PACKET_HEADER_SIZE offsetof(ST_BULK_IO, Data)

static u16 pax_packet_len(const ST_BULK_IO *packet)
{
	return get_unaligned_le16(&packet->Len);
}

static void pax_packet_set_len(ST_BULK_IO *packet, u16 len)
{
	put_unaligned_le16(len, &packet->Len);
}

static u16 pax_device_version(const struct tty_pos *pdx)
{
	return le16_to_cpu(pdx->udev->descriptor.bcdDevice);
}

static u8 pax_thread_state(const struct tty_pos *pdx)
{
	return READ_ONCE(pdx->ThreadState);
}

static bool pax_tx_empty(struct tty_pos *pdx)
{
	unsigned long flags;
	bool empty;

	spin_lock_irqsave(&pdx->lock, flags);
	empty = IS_POOL_EMPTY(pdx->TxPool);
	spin_unlock_irqrestore(&pdx->lock, flags);

	return empty;
}

static unsigned int pax_tx_used(struct tty_pos *pdx)
{
	unsigned long flags;
	unsigned int used;

	spin_lock_irqsave(&pdx->lock, flags);
	used = GET_USING_POOL(pdx->TxPool);
	spin_unlock_irqrestore(&pdx->lock, flags);

	return used;
}

static void pax_decode_state(ST_BIO_STATE *state, const u8 *data)
{
	state->TxBufSize = get_unaligned_le32(data);
	state->RxBufSize = get_unaligned_le32(data + sizeof(__le32));
	state->TxLeft = get_unaligned_le32(data + 2 * sizeof(__le32));
	state->RxLeft = get_unaligned_le32(data + 3 * sizeof(__le32));
}

static unsigned char ResetPipePort(struct tty_pos *dev)
{
	return 0;
#if 0
	struct tty_pos *pdx = dev;
	int retval;

	retval = usb_clear_halt(pdx->udev, usb_sndbulkpipe(pdx->udev,
	    pdx->bulk_out_epAddr));
	if (retval) {
		ERR("%s - ERROR CLEAR %X HALT = %d",
		    __func__, pdx->bulk_out_epAddr, retval);
		goto reset_port;
	}

	retval = usb_clear_halt(pdx->udev, usb_rcvbulkpipe(pdx->udev,
	    pdx->bulk_in_epAddr));
	if (retval) {
		ERR("%s - ERROR CLEAR %X HALT = %d",
		    __func__, pdx->bulk_in_epAddr, retval);
		goto reset_port;
	}

	return 0;

 reset_port:
	retval = usb_reset_device(pdx->udev);
	if (retval) {
		ERR("%s - ERROR RESETTING DEVICE: %d", __func__, retval);
	}

	return retval;
#endif
}

static int VerifyChecksum(ST_BULK_IO *p_bio)
{
	unsigned char a, b;
	int i, dn;

	dn = pax_packet_len(p_bio) + PAX_PACKET_HEADER_SIZE;
	a = 0;

	for (i = 2; i < dn; i++) {
		a ^= ((unsigned char *)p_bio)[i];
	}

	a ^= p_bio->SeqNo & 0x0f;
	a ^= p_bio->ReqType & 0x0f;
	b = (p_bio->SeqNo & 0xf0) + (p_bio->ReqType >> 4);
	if (a != b)
		return 1;

	/* clear checksum field */
	p_bio->SeqNo &= 0x0f;
	p_bio->ReqType &= 0x0f;
	return 0;
}

static void SetChecksum(ST_BULK_IO *p_bio)
{
	unsigned char a;
	int i, dn;

	dn = pax_packet_len(p_bio) + PAX_PACKET_HEADER_SIZE;
	a = 0;

	for (i = 2; i < dn; i++) {
		a ^= ((unsigned char *)p_bio)[i];
	}

	a ^= p_bio->SeqNo & 0x0f;
	a ^= p_bio->ReqType & 0x0f;

	/* fill high 4 bits of checksum into high 4 bits of ID field */
	p_bio->SeqNo = (p_bio->SeqNo & 0x0f) | (a & 0xf0);

	/* fill low 4 bits of checksum into high 4 bits of REQ_TYPE field */
	p_bio->ReqType |= (a << 4);
}

static unsigned char GetXOR(unsigned char *buf,unsigned int len)
{
	unsigned char a;
	unsigned int i;

	for(i=0,a=0;i<len;i++)
	  a^=buf[i];

	return a;
}

#if (LINUX_VERSION_CODE >KERNEL_VERSION(2,6,18))
static void UrbCallBack(struct urb *urb)
#else
static void UrbCallBack(struct urb *urb,struct pt_regs *regs)
#endif
{
	struct tty_pos *pdx;

	pdx = (struct tty_pos *)urb->context;

	atomic_set(&pdx->urb_done, 1);
	wake_up(&pdx->urb_wait);
}

static int SendAndWaitUrb(struct tty_pos *dev, unsigned int pipe,
    unsigned char *buffer, unsigned int length,
    unsigned int *act_length)
{
	struct tty_pos *pdx = dev;
	unsigned int actlen = 0;
	unsigned int tlen;
	int retval = 0;

	*act_length = 0;
	while (actlen < length) {
		tlen = min_t(unsigned int, length - actlen,
		    MAX_TRANSFER_SIZE);

		atomic_set(&pdx->urb_done, 0);
		usb_fill_bulk_urb(pdx->urb, pdx->udev, pipe, buffer + actlen,
		    tlen, UrbCallBack, pdx);

		/* send the data out the bulk port */
		retval = usb_submit_urb(pdx->urb, GFP_KERNEL);
		if (retval) {
			ERR("%s - failed to submit URB: %d\n", __func__,
			    retval);
			goto out;
		}

		retval = wait_event_timeout(pdx->urb_wait,
		    atomic_read(&pdx->urb_done), pdx->timeout_jiffies);
		if (!retval) {
			usb_kill_urb(pdx->urb);
			retval = -ETIMEDOUT;
			goto out;
		}

		if (pdx->urb->status) {
			retval = pdx->urb->status;
			goto out;
		}

		actlen += pdx->urb->actual_length;
		if (pdx->urb->actual_length != tlen)
			break;
	}

	*act_length = actlen;
	return 0;

out:
	ERR("%s - transfer failed: %d, done: %d, length: %u, "
	    "actual: %u, pipe: %#x\n", __func__, retval,
	    atomic_read(&pdx->urb_done), length, actlen, pipe);
	return retval;
}

/* error codes: 11~29 */
static int ProcessCommand(struct tty_pos *dev)
{
	struct tty_pos *pdx = dev;
	unsigned int actlen;
	unsigned int packet_size;
	unsigned int remaining;
	unsigned char *buf = (unsigned char *)pdx->BioPack;
	unsigned char req_type;
	u16 packet_len;
	bool protocol_v3;
	int retval;

	/* stage 1: send command pack */
	if (pdx->urb == NULL)
		return -ENODEV;

	if (pdx->urb->status == -EINPROGRESS)
		return -EBUSY;

	protocol_v3 = pax_device_version(pdx) >= 0x300;
	packet_len = pax_packet_len(pdx->BioPack);
	if (packet_len > MAX_DATA || (protocol_v3 && packet_len == MAX_DATA))
		return -EMSGSIZE;

	if (protocol_v3) {
		pax_packet_set_len(pdx->BioPack, packet_len + 1);
		pdx->BioPack->Data[packet_len] = GetXOR(buf,
		    packet_len + PAX_PACKET_HEADER_SIZE);
	} else {
		SetChecksum(pdx->BioPack);
	}

	req_type = pdx->BioPack->ReqType & 0x0f;
	packet_size = pax_packet_len(pdx->BioPack) + PAX_PACKET_HEADER_SIZE;
	retval = SendAndWaitUrb(pdx,
	    usb_sndbulkpipe(pdx->udev, pdx->bulk_out_epAddr), buf,
	    packet_size, &actlen);

	if (retval != 0)
		return retval;

	/* stage 2: receive answer pack */
	pdx->BioPack->SeqNo = 0;
	pdx->BioPack->ReqType = 0;
	pax_packet_set_len(pdx->BioPack, 0);

	retval = SendAndWaitUrb(pdx,
	    usb_rcvbulkpipe(pdx->udev, pdx->bulk_in_epAddr), buf,
	    MAX_TRANSFER_SIZE, &actlen);
	if (retval != 0)
		return retval;
	if (actlen < PAX_PACKET_HEADER_SIZE)
		return -EPROTO;

	packet_len = pax_packet_len(pdx->BioPack);
	if (packet_len > MAX_DATA)
		return -EMSGSIZE;
	packet_size = packet_len + PAX_PACKET_HEADER_SIZE;

	if (packet_size > MAX_TRANSFER_SIZE) {
		if (req_type != READ_COMMAND || actlen != MAX_TRANSFER_SIZE)
			return -EPROTO;

		remaining = packet_size - MAX_TRANSFER_SIZE;
		retval = SendAndWaitUrb(pdx,
		    usb_rcvbulkpipe(pdx->udev, pdx->bulk_in_epAddr),
		    buf + MAX_TRANSFER_SIZE, remaining, &actlen);
		if (retval != 0)
			return retval;
		if (actlen != remaining)
			return -EPROTO;
	} else if (actlen < packet_size) {
		return -EPROTO;
	}

	if (protocol_v3) {
		if (packet_len < 1)
			return -EBADMSG;
		if (GetXOR(buf, packet_size)) {
			ERR("verify checksum failed: seq: %02x, type: %02x, "
			    "length: %u\n", pdx->BioPack->SeqNo,
			    pdx->BioPack->ReqType, packet_len);
			return -EBADMSG;
		}
		pax_packet_set_len(pdx->BioPack, packet_len - 1);
	} else if (VerifyChecksum(pdx->BioPack)) {
		ERR("verify checksum failed: seq: %02x, type: %02x, "
		    "length: %u\n", pdx->BioPack->SeqNo,
		    pdx->BioPack->ReqType, packet_len);
		return -EBADMSG;
	}

	return 0;
}

static void SleepMs(unsigned int nMs, struct tty_pos *dev)
{
	struct tty_pos *pdx = dev;

	unsigned int timeout = (nMs * HZ / 1000);
	if (timeout < 1) {
		timeout = 1;
	}

	wait_event_timeout(pdx->write_wait,
	    atomic_read(&pdx->write_flag) || kthread_should_stop(), timeout);
}

static int ThreadProcessing(void *data)
{
	struct tty_pos *pdx = data;
	unsigned char loops;
	int retval=0;
	unsigned int i, rlen, wlen;
	struct tty_struct *tty=NULL;
	unsigned long flags;

	if(pdx==NULL)
	{
		return -EINVAL;
	}

	tty = pdx->tty;
	if(tty==NULL)
	{
		retval = -EIO;
		goto exit;
	}

//RESTART:
#if 0
	retval = ResetPipePort(pdx);
	if (retval != 0) {
		retval = 1;
		goto exit;
	}
#endif
	if (pax_device_version(pdx) >= 0x300)
    {
        retval =usb_control_msg(pdx->udev,usb_sndctrlpipe(pdx->udev, 0),
            0x01,0x40,0x300,0,
            0,0,5000);
        if(retval <0)
        {
            ERR("set host error :%d\n",retval);
            retval = -EPIPE;
            goto exit;
        }
    }

	for (loops = 0; pax_device_version(pdx) >= 0x200 &&
	    loops < MAX_RETRY_S; loops++)
    {
		if(!loops)pdx->SeqCount = (pdx->SeqCount + 1) & 0x0f;
		pdx->BioPack->SeqNo = pdx->SeqCount;
		pdx->BioPack->ReqType = MAXDATA_COMMAND;
		pax_packet_set_len(pdx->BioPack, 0);
        retval = ProcessCommand((struct tty_pos *)pdx);

		if(retval!=0)
		{
			if (retval > 0)
				retval += 400;
            goto loop_g_tail;
        }
		if (pax_packet_len(pdx->BioPack) != 2)
        {
            retval=430;
            goto loop_g_tail;
        }
		if (pdx->BioPack->SeqNo != pdx->SeqCount)
        {
			retval = 431;
			goto loop_g_tail;
		}

		if (pdx->BioPack->ReqType != MAXDATA_COMMAND)
        {
			retval = 432;
			goto loop_g_tail;
		}

		if (pax_packet_len(pdx->BioPack) == 0)
        {
            retval = 433;
            goto loop_g_tail;
        }

		pdx->maxdata = get_unaligned_le16(pdx->BioPack->Data);
		if (pdx->maxdata < 2) {
			retval = 434;
			goto loop_g_tail;
		}
        if(pdx->maxdata>sizeof(pdx->BioPack->Data))
            pdx->maxdata = sizeof(pdx->BioPack->Data);

        INFO("maxdata:%d\n",pdx->maxdata);
 loop_g_tail:
		if (retval == 0)
			break;
		ERR("GET_DATA_INFO RETRY, loop: %d, err: %d, seq: %02X\n",
		    loops, retval, pdx->SeqCount);
		ResetPipePort(pdx);
    }
    if(retval)goto exit;

	while (pax_thread_state(pdx) == THREAD_RUNNING &&
	    !kthread_should_stop()) {

		/* get device buffer status */
		for (loops = 0; (loops < MAX_RETRY_S) &&
		    (pax_thread_state(pdx) == THREAD_RUNNING) &&
		    !kthread_should_stop(); loops++) {
			/* building command pack */
			if(!loops)pdx->SeqCount = (pdx->SeqCount + 1) & 0x0f;
			pdx->BioPack->SeqNo = pdx->SeqCount;
			pdx->BioPack->ReqType = STATUS_COMMAND;
			pax_packet_set_len(pdx->BioPack, 0);

			retval = ProcessCommand((struct tty_pos *)pdx);
			if (retval != 0) {
				if (retval > 0)
					retval += 100;
				goto loop_s_tail;
			}

			if (pax_packet_len(pdx->BioPack) != 16) {
				ERR("response length: %u\n",
				    pax_packet_len(pdx->BioPack));
				retval = 130;
				goto loop_s_tail;
			}

			if (pdx->BioPack->SeqNo != pdx->SeqCount) {
				retval = 131;
				goto loop_s_tail;
			}

			if (pdx->BioPack->ReqType != STATUS_COMMAND) {
				retval = 132;
				goto loop_s_tail;
			}

			pax_decode_state(&pdx->BioDevState, pdx->BioPack->Data);

			if ((!pdx->BioDevState.TxLeft) &&
			    pax_tx_empty(pdx)) {
				SleepMs(1, (struct tty_pos *)pdx);
			}

 loop_s_tail:
			if (retval == 0)
				break;
			ERR("STATUS RETRY, loop: %d, err: %d, seq: %02X\n",
			    loops, retval, pdx->SeqCount);
			ResetPipePort(pdx);
		}

		if (retval != 0)
			goto exit;

 r_process:	/* read from usb device */

		for (loops = 0; (loops < MAX_RETRY_S) &&
		    (pax_thread_state(pdx) == THREAD_RUNNING) &&
		    !kthread_should_stop(); loops++) {
			if (!pdx->BioDevState.TxLeft)
				goto w_process;

			rlen = pdx->BioDevState.TxLeft;

			if (rlen > (pdx->maxdata-1)) {
				rlen = pdx->maxdata-1;
			}
            //tmpd=rlen;
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
            rlen = tty_buffer_request_room(&pos_port[pdx->devIndex],rlen);
#else
			rlen = tty_buffer_request_room(tty, rlen);
#endif
//            if(tmpd>rlen)
  //          {
    //            INFO("wantlen:%d,but len:%d..........\n",tmpd,rlen);
      //      }
            if(rlen==0)goto w_process;
			if (!loops) {
				pdx->SeqCount = (pdx->SeqCount + 1) & 0x0f;
			}

			pdx->BioPack->SeqNo = pdx->SeqCount;
			pdx->BioPack->ReqType = READ_COMMAND;
			pax_packet_set_len(pdx->BioPack, 2);
			/* in dlen required */
			pdx->BioPack->Data[0] = (unsigned short)rlen & 0xff;
			pdx->BioPack->Data[1] = (unsigned short)rlen >> 8;

			retval = ProcessCommand((struct tty_pos *)pdx);
			if (retval != 0) {
				if (retval > 0)
					retval += 200;
				goto loop_r_tail;
			}

			if (pdx->BioPack->SeqNo != pdx->SeqCount) {
				retval = 231;
				goto loop_r_tail;
			}

			if (pdx->BioPack->ReqType != READ_COMMAND) {
				if ((pdx->BioPack->ReqType == STATUS_COMMAND) &&
				    (pax_packet_len(pdx->BioPack) >=
				    sizeof(pdx->BioDevState))) {
					pax_decode_state(&pdx->BioDevState,
					    pdx->BioPack->Data);
					goto w_process;	/* no data to fetch */
				}

				retval = 232;
				ERR("  %02X, ERROR req_type: %02X.\n",
				    pdx->SeqCount, pdx->BioPack->ReqType);

				goto loop_r_tail;
			}

			if (pax_packet_len(pdx->BioPack) > rlen) {
				ERR("MORE DATA FETCHED THAN DECLARED, NEED: "
				    "%d, RN: %u\n", rlen,
				    pax_packet_len(pdx->BioPack));
				retval = 234;
				goto exit;
			}

			rlen = pax_packet_len(pdx->BioPack);
#if 0
			for (j = 0; j < rlen - 1; j++) {
				if ((pdx->BioPack.Data[j] + 1 !=
				    pdx->BioPack.Data[j + 1])
				    && (pdx->BioPack.Data[j + 1] != 0)) {
					inerr = 235;
					goto exit;
				}
			}
#endif
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
            tty_insert_flip_string(&pos_port[pdx->devIndex], pdx->BioPack->Data, rlen);
			tty_flip_buffer_push(&pos_port[pdx->devIndex]);
#else
			tty_insert_flip_string(tty, pdx->BioPack->Data, rlen);
			tty_flip_buffer_push(tty);
#endif
			pdx->BioDevState.TxLeft -= rlen;
#if 0
			INFO("%02X, RN: %d\n", pdx->SeqCount,rlen);
#endif

			if (pdx->BioDevState.TxLeft)
				goto r_process;
 loop_r_tail:
			if (retval == 0)
				break;

			ERR("RX RETRY, loop: %d, err: %d, SEQ: %02X\n",
			    loops, retval, pdx->SeqCount);

			ResetPipePort(pdx);
		}

		if (retval)
			goto exit;

 w_process:	/* write to usb device */

		wlen = pax_tx_used(pdx);
		if(wlen==0)
		{
			tty_wakeup(tty);
			continue;
		}

		if (wlen > (pdx->maxdata-1)) {
			wlen = pdx->maxdata-1;
		}

		if (wlen > pdx->BioDevState.RxLeft) {
			wlen = pdx->BioDevState.RxLeft;
		}

		for (loops = 0; (loops < MAX_RETRY_S) &&
		    (pax_thread_state(pdx) == THREAD_RUNNING) &&
		    !kthread_should_stop(); loops++) {
			if (wlen == 0)
				break;

			if (!loops) {
				pdx->SeqCount = (pdx->SeqCount + 1) & 0x0f;
			}

			pdx->BioPack->SeqNo = pdx->SeqCount;
			pdx->BioPack->ReqType = WRITE_COMMAND;
			pax_packet_set_len(pdx->BioPack, wlen);

			spin_lock_irqsave(&pdx->lock, flags);
			for (i = 0; i < wlen; i++) {
				pdx->BioPack->Data[i] =
				    pdx->TxPool.Buffer[(pdx->TxPool.ReadPos +
				    i) % POOL_SIZE];
			}
			spin_unlock_irqrestore(&pdx->lock, flags);

			retval = ProcessCommand((struct tty_pos *)pdx);
			if (retval != 0) {
				if (retval > 0)
					retval += 300;
				goto loop_w_tail;
			}

			if (pax_packet_len(pdx->BioPack) != 16) {
				retval = 330;
				goto loop_w_tail;
			}

			if (pdx->BioPack->SeqNo != pdx->SeqCount) {
				retval = 331;

				ERR("***** Mismatched with SEQ: %02X, "
				    "wlen: %d, loop: %d\n", pdx->SeqCount,
				    wlen, loops);

				ERR(" SEQ: %02X, type: %02X, dn: %d\n",
				    pdx->BioPack->SeqNo, pdx->BioPack->ReqType,
				    pax_packet_len(pdx->BioPack));

			for (i = 0; i < pax_packet_len(pdx->BioPack); i++) {
					INFO("%02X ", pdx->BioPack->Data[i]);
				}

				if (((pdx->BioPack->SeqNo + 1) % 16) ==
				    pdx->SeqCount)
					goto loop_w_tail;

				goto exit;
			}	/* mismatched seq_no */

			if (pdx->BioPack->ReqType != STATUS_COMMAND) {
				retval = 332;

				ERR(" SEQ: %02X, type: %02X, dn: %d\n",
				    pdx->BioPack->SeqNo, pdx->BioPack->ReqType,
				    pax_packet_len(pdx->BioPack));

				for (i = 0; i < sizeof(pdx->BioPack->Data);
				    i++) {
					INFO("%02X ", pdx->BioPack->Data[i]);
				}

				INFO("\n");

				goto exit;
			}	/* mismatched req_type */
#if 0
			INFO("%02X, WN: %d\n", pdx->SeqCount,wlen);
#endif
			spin_lock_irqsave(&pdx->lock, flags);
			if (pdx->TxPool.ReadPos != pdx->TxPool.WritePos) {
				pdx->TxPool.ReadPos =
				    (pdx->TxPool.ReadPos + wlen) % POOL_SIZE;
			}
			spin_unlock_irqrestore(&pdx->lock, flags);
			pax_decode_state(&pdx->BioDevState, pdx->BioPack->Data);

			tty_wakeup(tty);
			if (!pax_tx_empty(pdx))
				goto w_process;

			atomic_set(&pdx->write_flag, 0);
 loop_w_tail:
			if (retval == 0)
				break;

			ERR("TX RETRY, loop: %d, err: %d, SEQ: %02X\n",
			    loops, retval, pdx->SeqCount);

			ResetPipePort(pdx);
		}

		if (retval)
			goto exit;
	}

 exit:
	if ((retval != 0) && (atomic_read(&pdx->discon)==0)) {
		ERR("%s %02X, ERR: %d\n",__func__, pdx->SeqCount, retval);

		ResetPipePort(pdx);
	}

	if(tty!=NULL)
	{
		spin_lock_irqsave(&pdx->lock, flags);
		INIT_POOL_BUFFER(pdx->TxPool);
		spin_unlock_irqrestore(&pdx->lock, flags);

		for(i=0;i<10;i++)
		{
			tty_wakeup(tty);
			msleep(1);
		}
	}

	spin_lock_irqsave(&pdx->lock, flags);
	WRITE_ONCE(pdx->ThreadState, THREAD_INIT);
	spin_unlock_irqrestore(&pdx->lock, flags);
	INFO("ThreadProcessing Exit\n");
	return 0;
}

static void pos_delete(struct kref *kref)
{
	struct tty_pos *pdx = to_pos_dev(kref);

	mutex_lock(&pdx_table_lock);
	if (pdx_table[pdx->devIndex] == pdx)
		pdx_table[pdx->devIndex] = NULL;
	mutex_unlock(&pdx_table_lock);
	usb_free_urb(pdx->urb);
	usb_put_dev(pdx->udev);
	kfree(pdx->BioPack);
	kvfree(pdx);
}

static void pos_stop_thread(struct tty_pos *pdx)
{
	struct task_struct *thread;
	unsigned long flags;

	spin_lock_irqsave(&pdx->lock, flags);
	thread = pdx->thread;
	pdx->thread = NULL;
	if (THREAD_IS_RUNNING(pax_thread_state(pdx)))
		WRITE_ONCE(pdx->ThreadState, THREAD_STOPPED);
	spin_unlock_irqrestore(&pdx->lock, flags);

	if (!thread)
		return;

	atomic_set(&pdx->write_flag, 1);
	wake_up(&pdx->write_wait);
	usb_kill_urb(pdx->urb);
	kthread_stop(thread);
	put_task_struct(thread);

	spin_lock_irqsave(&pdx->lock, flags);
	WRITE_ONCE(pdx->ThreadState, THREAD_INIT);
	spin_unlock_irqrestore(&pdx->lock, flags);
}

static int pos_open(struct tty_struct *tty, struct file *filp)
{
	struct tty_pos *pdx;
	struct task_struct *thread;
    volatile unsigned int cnt=0;
    int ret=0;
	unsigned long flags;

    INFO("%s,tty:%p,filp:%p\n",__func__,tty,filp);

    if(tty==NULL)return -EINVAL;
    if(tty->index >= POS_TTY_MINORS || tty->index<0)return -ECHRNG;

	mutex_lock(&pdx_table_lock);
	pdx = pdx_table[tty->index];
	if (pdx == NULL || atomic_read(&pdx->discon) ||
	    !kref_get_unless_zero(&pdx->kref)) {
		mutex_unlock(&pdx_table_lock);
		return -ENODEV;
	}
	mutex_unlock(&pdx_table_lock);

	if (pdx->interface == NULL || atomic_read(&pdx->discon)) {
		ret = -EIO;
		goto out_put;
	}

	spin_lock_irqsave(&pdx->lock, flags);
    if(THREAD_IS_RUNNING(pax_thread_state(pdx)))
	{
		atomic_inc(&pdx->openCnt);
		spin_unlock_irqrestore(&pdx->lock, flags);
		return 0;
	}
	spin_unlock_irqrestore(&pdx->lock, flags);

	tty->driver_data = pdx;
	pdx->tty = tty;

    cnt = 0;
    while (pax_thread_state(pdx) != THREAD_INIT)
    {
        msleep(100);
        if(cnt++>50)
        {
            ret = -EBUSY;
			ERR("DEVICE BUSY state:0x%X\n",
			    pax_thread_state(pdx));
            goto exit;
        }
        if(atomic_read(&pdx->discon)==1)
        {
            ret = -EIO;
            goto exit;
        }
    }

	pos_stop_thread(pdx);

    #if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
    tty_port_tty_set(&pos_port[pdx->devIndex], tty);
    #endif

	thread = kthread_create(ThreadProcessing, pdx, "ttyPos/%u",
	    pdx->devIndex);
	if (IS_ERR(thread)) {
		ret = PTR_ERR(thread);
		ERR("failed to create kernel thread: %d\n", ret);
		goto exit;
	}
	get_task_struct(thread);
	spin_lock_irqsave(&pdx->lock, flags);
	if (atomic_read(&pdx->discon)) {
		spin_unlock_irqrestore(&pdx->lock, flags);
		kthread_stop(thread);
		put_task_struct(thread);
		ret = -ENODEV;
		goto exit;
	}
	pdx->thread = thread;
	WRITE_ONCE(pdx->ThreadState, THREAD_RUNNING);
	spin_unlock_irqrestore(&pdx->lock, flags);
	wake_up_process(thread);
    atomic_inc(&pdx->openCnt);

exit:
	if (ret) {
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
		tty_port_tty_set(&pos_port[pdx->devIndex], NULL);
#endif
		pdx->tty = NULL;
		tty->driver_data = NULL;
	}
	if (!ret)
		return 0;
out_put:
	kref_put(&pdx->kref, pos_delete);
	return ret;
}

static void pos_close(struct tty_struct *tty, struct file *filp)
{
	struct tty_pos *pdx;
	int i;
	unsigned long flags;

    INFO("%s\n",__func__);

	if(tty==NULL)return;

	pdx = tty->driver_data;
	if (pdx == NULL)return;

    if(atomic_read(&pdx->openCnt)==0)return;
    atomic_dec(&pdx->openCnt);
	if(atomic_read(&pdx->openCnt))
	{
		kref_put(&pdx->kref, pos_delete);
        return;
	}

	for(i=0;i<10;i++)
	{
		if (pax_thread_state(pdx) != THREAD_RUNNING)
			break;
		if (pax_tx_empty(pdx))
			break;
		msleep(50);
	}

	pos_stop_thread(pdx);
	spin_lock_irqsave(&pdx->lock, flags);
	INIT_POOL_BUFFER(pdx->TxPool);
	spin_unlock_irqrestore(&pdx->lock, flags);
	for (i = 0; i < 3; i++) {
		tty_wakeup(tty);
		msleep(1);
	}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
	tty_port_tty_set(&pos_port[pdx->devIndex], NULL);
#endif
	pdx->tty = NULL;
	tty->driver_data = NULL;
	kref_put(&pdx->kref, pos_delete);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
static ssize_t pos_write(struct tty_struct *tty, const u8 *buf, size_t count)
#else
static int pos_write(struct tty_struct *tty, const unsigned char *buf, int count)
#endif
{
	struct tty_pos *pdx = tty->driver_data;
	unsigned int wn, i;
	int retval;
	unsigned long flags;

	if (!pdx)
		return -ENODEV;

	if (pdx->interface == NULL || atomic_read(&pdx->discon))
		return -EIO;

	if (!THREAD_IS_RUNNING(pax_thread_state(pdx))) {
		retval = -EIO;
		goto exit;
	}

	if (count == 0) {
		retval = 0;
		goto exit;
	}

	spin_lock_irqsave(&pdx->lock, flags);
	wn = GET_SPACE_POOL(pdx->TxPool);
	if (wn >= count) {
		wn = count;
	}
    else if(wn == 0)
	{
		spin_unlock_irqrestore(&pdx->lock, flags);
		retval = 0;
        goto exit;
	}

	for (i = 0; i < wn; i++) {
		pdx->TxPool.Buffer[(pdx->TxPool.WritePos + i) % POOL_SIZE] =
		    buf[i];
	}

	pdx->TxPool.WritePos = (pdx->TxPool.WritePos + wn) % POOL_SIZE;
	retval = wn;
    spin_unlock_irqrestore(&pdx->lock, flags);

	atomic_set(&pdx->write_flag, 1);
	wake_up(&pdx->write_wait);
 exit:
	return retval;
}

static unsigned int pos_write_room(struct tty_struct *tty)
{
	struct tty_pos *pdx = tty->driver_data;
	int room = -EINVAL;
	unsigned long flags;

	if (!pdx)return 0;
	spin_lock_irqsave(&pdx->lock, flags);
	room = GET_SPACE_POOL(pdx->TxPool);
	spin_unlock_irqrestore(&pdx->lock, flags);
	return room;
}
#if LINUX_VERSION_CODE < KERNEL_VERSION(3,0,0)
static int pos_ioctl(struct tty_struct *tty, struct file *filp,
    unsigned int cmd, unsigned long arg)
#else
static int pos_ioctl(struct tty_struct *tty, unsigned int cmd,
    unsigned long arg)
#endif
{
	struct tty_pos *pdx = tty->driver_data;

	if (!pdx)
		return -ENODEV;

	switch (cmd) {
	case TIOCGSERIAL:
	case TIOCMIWAIT:
	case TIOCGICOUNT:
	default:
		break;
	}
	return -ENOIOCTLCMD;
}

#define RELEVANT_IFLAG(iflag) \
	((iflag) & (IGNBRK | BRKINT | IGNPAR | PARMRK | INPCK))

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0))
static void pos_set_termios(struct tty_struct *tty,
    const struct ktermios *old_termios)
#elif (LINUX_VERSION_CODE > KERNEL_VERSION(2,6,18))
static void pos_set_termios(struct tty_struct *tty,
    struct ktermios *old_termios)
#else
static void pos_set_termios(struct tty_struct *tty,
    struct termios *old_termios)
#endif
{
	unsigned int cflag;

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
    cflag = tty->termios.c_cflag;
#else
	cflag = tty->termios->c_cflag;
#endif
	/* check that they really want us to change something */
	if (old_termios) {
		if ((cflag == old_termios->c_cflag) &&
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
            (RELEVANT_IFLAG(tty->termios.c_iflag) ==
#else
		    (RELEVANT_IFLAG(tty->termios->c_iflag) ==
#endif
		    RELEVANT_IFLAG(old_termios->c_iflag))) {
#if 0
			INFO(" - nothing to change...\n");
#endif
			return;
		}
	}
#if 0
	/* get the byte size */
	switch (cflag & CSIZE) {
	case CS5:
		INFO(" - data bits = 5\n");
		break;
	case CS6:
		INFO(" - data bits = 6\n");
		break;
	case CS7:
		INFO(" - data bits = 7\n");
		break;
	default:
	case CS8:
		INFO(" - data bits = 8\n");
		break;
	}

	/* determine the parity */
	if (cflag & PARENB) {
		if (cflag & PARODD) {
			INFO(" - parity = odd\n");
		}
		else {
			INFO(" - parity = even\n");
		}
	}
	else {
		INFO(" - parity = none\n");
	}

	/* figure out the stop bits requested */
	if (cflag & CSTOPB) {
		INFO(" - stop bits = 2\n");
	}
	else {
		INFO(" - stop bits = 1\n");
	}

	/* figure out the hardware flow control settings */
	if (cflag & CRTSCTS) {
		INFO(" - RTS/CTS is enabled\n");
	}
	else {
		INFO(" - RTS/CTS is disabled\n");
	}

	/* determine software flow control.
	 * if we are implementing XON/XOFF, set the start and
	 * stop character in the device */
	if (I_IXOFF(tty) || I_IXON(tty)) {
		unsigned char stop_char = STOP_CHAR(tty);
		unsigned char start_char = START_CHAR(tty);

		/* if we are implementing INBOUND XON/XOFF */
		if (I_IXOFF(tty)) {
			INFO(" - INBOUND XON/XOFF is enabled, "
			    "XON = %2x, XOFF = %2x", start_char, stop_char);
		}
		else {
			INFO(" - INBOUND XON/XOFF is disabled");
		}

		/* if we are implementing OUTBOUND XON/XOFF */
		if (I_IXON(tty)) {
			INFO(" - OUTBOUND XON/XOFF is enabled, "
			    "XON = %2x, XOFF = %2x", start_char, stop_char);
		}
		else {
			INFO(" - OUTBOUND XON/XOFF is disabled");
		}
	}

	/* get the baud rate wanted */
	INFO(" - baud rate = %d\n", tty_get_baud_rate(tty));
#endif
}

static void pos_throttle(struct tty_struct *tty)
{
	/* INFO("pos_throttle\n"); */
}

static void pos_unthrottle(struct tty_struct *tty)
{
	/* INFO("pos_unthrottle\n"); */
}

static void pos_flush_buffer(struct tty_struct *tty)
{
	struct tty_pos *pdx;
	unsigned long flags;

	if(tty==NULL)return;
	pdx = tty->driver_data;
	if (!pdx)return;

	spin_lock_irqsave(&pdx->lock, flags);
	INIT_POOL_BUFFER(pdx->TxPool);
	spin_unlock_irqrestore(&pdx->lock, flags);
	tty_wakeup(tty);
}

static unsigned int pos_chars_in_buffer(struct tty_struct *tty)
{
	int in_buf_len;
	struct tty_pos *pdx;
	unsigned long flags;

	if(tty==NULL)return 0;
	pdx = tty->driver_data;
	if (!pdx)return 0;
	if (atomic_read(&pdx->discon))return 0;

	spin_lock_irqsave(&pdx->lock, flags);
	in_buf_len = GET_USING_POOL(pdx->TxPool);
	spin_unlock_irqrestore(&pdx->lock, flags);
	return in_buf_len;
}

/* Our fake UART values */
#define MCR_DTR		0x01
#define MCR_RTS		0x02
#define MCR_LOOP	0x04
#define MSR_CTS		0x08
#define MSR_CD		0x10
#define MSR_RI		0x20
#define MSR_DSR		0x40

#if LINUX_VERSION_CODE < KERNEL_VERSION(3,0,0)
static int pos_tiocmget(struct tty_struct *tty, struct file *filp)
#else
static int pos_tiocmget(struct tty_struct *tty)
#endif
{
	struct tty_pos *pdx = tty->driver_data;
	unsigned int msr, mcr, result;
	unsigned long flags;

	if (!pdx)
		return -ENODEV;
    spin_lock_irqsave(&pdx->lock, flags);
	msr = pdx->msr;
	mcr = pdx->mcr;

	result = ((mcr & MCR_DTR) ? TIOCM_DTR : 0) |	/* DTR is set */
	    ((mcr & MCR_RTS) ? TIOCM_RTS : 0) |		/* RTS is set */
	    ((mcr & MCR_LOOP) ? TIOCM_LOOP : 0) |	/* LOOP is set */
	    ((msr & MSR_CTS) ? TIOCM_CTS : 0) |		/* CTS is set */
	    ((msr & MSR_CD) ? TIOCM_CAR : 0) |	/* Carrier detect is set */
	    ((msr & MSR_RI) ? TIOCM_RI : 0) |	/* Ring Indicator is set */
	    ((msr & MSR_DSR) ? TIOCM_DSR : 0);		/* DSR is set */
    spin_unlock_irqrestore(&pdx->lock, flags);
	return result;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(3,0,0)
static int pos_tiocmset(struct tty_struct *tty, struct file *filp,
    unsigned int set, unsigned int clear)
#else
static int pos_tiocmset(struct tty_struct *tty, unsigned int set,
    unsigned int clear)
#endif
{
	struct tty_pos *pdx = tty->driver_data;
	unsigned int mcr;
	unsigned long flags;

	if (!pdx)
		return -ENODEV;
	spin_lock_irqsave(&pdx->lock, flags);
	mcr = pdx->mcr;

	if (set & TIOCM_RTS) {
		mcr |= MCR_RTS;
	}
	if (set & TIOCM_DTR) {
		mcr |= MCR_DTR;		/* mcr |= MCR_RTS; */
	}

	if (clear & TIOCM_RTS) {
		mcr &= ~MCR_RTS;
	}
	if (clear & TIOCM_DTR) {
		mcr &= ~MCR_DTR;	/* mcr &= ~MCR_RTS; */
	}

	/* set the new MCR value in the device */
	pdx->mcr = mcr;
    spin_unlock_irqrestore(&pdx->lock, flags);
	return 0;
}

static const struct tty_operations pos_ops = {
	.open = pos_open,
	.close = pos_close,
	.write = pos_write,
	.write_room = pos_write_room,
	.ioctl = pos_ioctl,
	.set_termios = pos_set_termios,
	.throttle = pos_throttle,
	.unthrottle = pos_unthrottle,
	.flush_buffer = pos_flush_buffer,
	.chars_in_buffer = pos_chars_in_buffer,
	.tiocmget = pos_tiocmget,
	.tiocmset = pos_tiocmset,
};

struct tty_driver *pos_tty_driver;

static int pos_usb_probe(struct usb_interface *interface,
    const struct usb_device_id *id)
{
	struct tty_pos *pdx;
	struct usb_host_interface *iface_desc;
	struct usb_endpoint_descriptor *endpoint;
	struct device *tty_dev;

	int i, retval = -ENOMEM;

	mutex_lock(&pdx_table_lock);
    for(i=0;i<POS_TTY_MINORS;i++)
    {
		if (pdx_table[i] == NULL)
			break;
	}

	if (i == POS_TTY_MINORS) {
		mutex_unlock(&pdx_table_lock);
		return -ENOSPC;
	}

	pdx = kvzalloc(sizeof(*pdx), GFP_KERNEL);
	if (!pdx) {
		ERR("OUT OF MEMORY pdx\n");
		mutex_unlock(&pdx_table_lock);
		return -ENOMEM;
	}

	pdx->BioPack = kzalloc(sizeof(*pdx->BioPack), GFP_KERNEL);
	if (!pdx->BioPack) {
		ERR("OUT OF MEMORY BioPack\n");
		kvfree(pdx);
		mutex_unlock(&pdx_table_lock);
		return -ENOMEM;
	}


	INFO("ttyPos probe:%s %s,index:%d,PAGE_SIZE:%d\n",DRV_VERSION,VERSION_DATE,i,(unsigned int)PAGE_SIZE);

    atomic_set(&pdx->openCnt,0);
	pdx->devIndex = i;
	pdx_table[pdx->devIndex] = pdx;
	mutex_unlock(&pdx_table_lock);
    pdx->maxdata=508;
	WRITE_ONCE(pdx->ThreadState, THREAD_INIT);

	INIT_POOL_BUFFER(pdx->TxPool);

	pdx->timeout_jiffies = 1000 * HZ / 1000;		/* 1000ms */
	kref_init(&pdx->kref);
	init_waitqueue_head(&pdx->urb_wait);
	atomic_set(&pdx->urb_done, 0);

	init_waitqueue_head(&pdx->write_wait);
	atomic_set(&pdx->write_flag, 0);
	mutex_init(&pdx->io_mutex);
	spin_lock_init(&pdx->lock);

    atomic_set(&pdx->discon,0);

	pdx->udev = usb_get_dev(interface_to_usbdev(interface));
	pdx->interface = interface;
	INFO("bcdDevice:%X\n", pax_device_version(pdx));
	pdx->urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!pdx->urb) {
		retval = -ENOMEM;
		ERR("FAILED ALLOC URB!\n");
		goto error;
	}

	iface_desc = interface->cur_altsetting;

	for (i = 0; i < iface_desc->desc.bNumEndpoints; ++i) {
		endpoint = &iface_desc->endpoint[i].desc;

		if (!pdx->bulk_in_epAddr && usb_endpoint_is_bulk_in(endpoint)) {
			pdx->bulk_in_epAddr = endpoint->bEndpointAddress;
		} else if (!pdx->bulk_out_epAddr &&
		    usb_endpoint_is_bulk_out(endpoint)) {
			pdx->bulk_out_epAddr = endpoint->bEndpointAddress;
		}
	}
	if (!pdx->bulk_in_epAddr || !pdx->bulk_out_epAddr) {
		retval = -ENODEV;
		ERR("bulk IN and OUT endpoints are required\n");
		goto error;
	}

	if (pax_device_version(pdx) >= 0x300)
    {
        retval =usb_control_msg(pdx->udev,usb_sndctrlpipe(pdx->udev, 0),
            0x01,0x40,0x300,0,
            0,0,1000);
        if(retval <0)
        {
            ERR("set host error :%d\n",retval);
            retval = -EPIPE;
            goto error;
        }
    }

	usb_set_intfdata(interface, pdx);
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
	tty_dev = tty_port_register_device(&pos_port[pdx->devIndex],
	    pos_tty_driver, pdx->devIndex, &interface->dev);
#else
	tty_dev = tty_register_device(pos_tty_driver, pdx->devIndex,
	    &interface->dev);
#endif
	if (IS_ERR(tty_dev)) {
		retval = PTR_ERR(tty_dev);
		usb_set_intfdata(interface, NULL);
		goto error;
	}

	dev_info(&interface->dev, "USB POS device now attached to ttyPos%d\n",
	    pdx->devIndex);
	return 0;

 error:
	if (pdx) {
		kref_put(&pdx->kref, pos_delete);
	}

	ERR("--pos_probe error\n");
	return retval;
}

static void pos_usb_disconnect(struct usb_interface *interface)
{
	struct tty_pos *pdx;
	unsigned long flags;

    INFO("%s entry\n",__func__);

	pdx = usb_get_intfdata(interface);
	if (pdx == NULL)return;

	mutex_lock(&pdx_table_lock);
	spin_lock_irqsave(&pdx->lock, flags);
	atomic_set(&pdx->discon, 1);
	spin_unlock_irqrestore(&pdx->lock, flags);
	mutex_unlock(&pdx_table_lock);

	pos_stop_thread(pdx);

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
	tty_port_unregister_device(&pos_port[pdx->devIndex], pos_tty_driver,
	    pdx->devIndex);
	tty_port_tty_hangup(&pos_port[pdx->devIndex], false);
#else
	tty_unregister_device(pos_tty_driver, pdx->devIndex);
#endif

	usb_set_intfdata(interface, NULL);
	pdx->interface = NULL;

	kref_put(&pdx->kref, pos_delete);

    INFO("%s exit\n",__func__);
}

static int pos_usb_suspend(struct usb_interface *interface, pm_message_t message)
{
	struct tty_pos *pdx;

	INFO("%s \n",__func__);
	pdx = usb_get_intfdata(interface);
	if (pdx == NULL)return 0;

	if (THREAD_IS_RUNNING(pax_thread_state(pdx)))
		return -EBUSY;

	return 0;
}

static int pos_usb_resume(struct usb_interface *interface)
{
	INFO("%s \n",__func__);

	return 0;
}

#ifdef OLD_USB_DRIVER
static void pos_usb_pre_reset(struct usb_interface *intf)
{
	/* struct tty_pos *pdx = usb_get_intfdata(intf); */
}
static void pos_usb_post_reset(struct usb_interface *intf)
{
}
#else
#if (LINUX_VERSION_CODE > KERNEL_VERSION(2,6,18))
static int pos_usb_pre_reset(struct usb_interface *intf)
{
	/* struct tty_pos *pdx = usb_get_intfdata(intf); */
    INFO("%s\n",__func__);
	return 0;
}
static int pos_usb_post_reset(struct usb_interface *intf)
{
    INFO("%s\n",__func__);
	return 0;
}
#endif
#endif


static struct usb_driver pos_usb_driver = {
    .name   =       "ttyPos",
	.probe = pos_usb_probe,
	.disconnect = pos_usb_disconnect,
	.suspend = pos_usb_suspend,
	.resume = pos_usb_resume,
	#if (LINUX_VERSION_CODE > KERNEL_VERSION(2,6,18))
	.supports_autosuspend = 1,
	.pre_reset = pos_usb_pre_reset,
	.post_reset = pos_usb_post_reset,
    .reset_resume = pos_usb_resume,
	#endif
	.id_table = pos_usb_table,
};

/* Compatible with TTY_DRIVER_DYNAMIC_DEV and TTY_DRIVER_NO_DEVFS */
#define TTY_USB_DEV     0x0008

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))

static int pos_port_activate(struct tty_port *port, struct tty_struct *tty)
{
	return 0;
}

static void pos_port_shutdown(struct tty_port *port)
{

}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
static bool pos_carrier_raised(struct tty_port *port)
#else
static int pos_carrier_raised(struct tty_port *port)
#endif
{
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
static void pos_dtr_rts(struct tty_port *port, bool onoff)
#else
static void pos_dtr_rts(struct tty_port *port, int onoff)
#endif
{
}

static const struct tty_port_operations pos_port_ops = {
	.activate	= pos_port_activate,
	.shutdown	= pos_port_shutdown,
	.carrier_raised = pos_carrier_raised,
	.dtr_rts	= pos_dtr_rts,
};
#endif

static int __init pos_tty_init(void)
{
	int result,i;

	INFO("ttyPos:%s %s\n",DRV_VERSION,VERSION_DATE);

    for(i=0;i<POS_TTY_MINORS;i++)
		pdx_table[i] = NULL;

	//pos_tty_driver = alloc_tty_driver(POS_TTY_MINORS);
	pos_tty_driver = tty_alloc_driver(POS_TTY_MINORS, 0);
	if (!pos_tty_driver)
		return -ENOMEM;

	pos_tty_driver->owner = THIS_MODULE;
	pos_tty_driver->driver_name = "usbpos";
	pos_tty_driver->name = 	"ttyPos";
	pos_tty_driver->major = 0;//POS_TTY_MAJOR;//The major number will be chosen dynamically
	pos_tty_driver->minor_start = 0;
	pos_tty_driver->type = TTY_DRIVER_TYPE_SERIAL;
	pos_tty_driver->subtype = SERIAL_TYPE_NORMAL;
	pos_tty_driver->flags = TTY_DRIVER_REAL_RAW | TTY_USB_DEV;
	pos_tty_driver->init_termios = tty_std_termios;
	pos_tty_driver->init_termios.c_cflag = B9600 | CS8 | CREAD
	    | HUPCL | CLOCAL;
#if (LINUX_VERSION_CODE > KERNEL_VERSION(2,6,18))
	tty_set_operations(pos_tty_driver, &pos_ops);
#else
	tty_set_operations(pos_tty_driver, (struct tty_operations *)&pos_ops);
#endif

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
	for (i = 0; i < POS_TTY_MINORS; i++)
    {
		tty_port_init(&pos_port[i]);
		pos_port[i].ops = &pos_port_ops;
		pos_port[i].close_delay     = HZ / 2;	/* .5 seconds */
		pos_port[i].closing_wait    = 30 * HZ;/* 30 seconds */
	}
#endif

	result = tty_register_driver(pos_tty_driver);
	if (result) {
		ERR("%s - tty_register_driver failed\n", __func__);
		goto byebye1;
	}

	result = usb_register(&pos_usb_driver);
	if (result) {
		ERR("%s - usb_register failed; err: %d\n",__func__, result);
        goto byebye2;
	}


	return 0;
byebye2:
	tty_unregister_driver(pos_tty_driver);
byebye1:
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
	for (i = 0; i < POS_TTY_MINORS; i++)
		tty_port_destroy(&pos_port[i]);
#endif
	tty_driver_kref_put(pos_tty_driver);

	return result;
}

static void __exit pos_tty_exit(void)
{
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
    int i;
#endif

	usb_deregister(&pos_usb_driver);
	tty_unregister_driver(pos_tty_driver);

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3,10,0))
	for (i = 0; i < POS_TTY_MINORS; i++)
		tty_port_destroy(&pos_port[i]);
#endif
	tty_driver_kref_put(pos_tty_driver);

    INFO("pos_tty_exit\n");
}

module_init(pos_tty_init);
module_exit(pos_tty_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("USB POS tty driver");
MODULE_VERSION(DRV_VERSION);
MODULE_ALIAS_LDISC(N_SLIP);

