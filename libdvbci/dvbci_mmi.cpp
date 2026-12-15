/* DVB CI MMI */
#include <stdlib.h>
#include <string.h>
#include <string>
#include <stdio.h>

#include "dvbci_mmi.h"
#include "dvbci_parse.h"
#include <ca_ci.h>

eDVBCIMMISession::eDVBCIMMISession(eDVBCISlot *tslot)
{
	slot = tslot;
	slot->hasMMIManager = true;
	slot->mmiSession = this;
}

eDVBCIMMISession::~eDVBCIMMISession()
{
	/* Send a message to Neutrino cam_menu handler */
	CA_MESSAGE *pMsg = (CA_MESSAGE *) malloc(sizeof(CA_MESSAGE));
	memset(pMsg, 0, sizeof(CA_MESSAGE));

	pMsg->MsgId = CA_MESSAGE_MSG_MMI_CLOSE;
	pMsg->SlotType = CA_SLOT_TYPE_CI;
	pMsg->Slot = slot->slot;
	cCA::GetInstance()->SendMessage(pMsg);

	slot->hasMMIManager = false;
	slot->mmiSession = NULL;
	slot->mmiOpened = false;
}

int eDVBCIMMISession::receivedAPDU(const unsigned char *tag, const void *data, int len)
{
	printf("[CI MMI] SESSION(%d)/MMI %02x %02x %02x: ", session_nb, tag[0], tag[1], tag[2]);
	for (int i = 0; i < len; i++)
		printf("%02x ", ((const unsigned char *)data)[i]);
	printf("\n");

	if ((tag[0] == 0x9f) && (tag[1] == 0x88))
	{
		/* from e2 mmi_ui.cpp */
		switch (tag[2])
		{
			case 0x00: /* close */
			{
				/* Send a message to Neutrino cam_menu handler */
				CA_MESSAGE *pMsg = (CA_MESSAGE *) malloc(sizeof(CA_MESSAGE));
				memset(pMsg, 0, sizeof(CA_MESSAGE));

				pMsg->MsgId = CA_MESSAGE_MSG_MMI_CLOSE;
				pMsg->SlotType = CA_SLOT_TYPE_CI;
				pMsg->Slot = slot->slot;
				stopMMI();
				cCA::GetInstance()->SendMessage(pMsg);
			}
			break;
			case 0x01: /* display control */
				state = stateDisplayReply;
				return 1;
				break;
			case 0x07: /* menu enq */
			{
				MMI_ENQUIRY_INFO *enquiry = (MMI_ENQUIRY_INFO *) malloc(sizeof(MMI_ENQUIRY_INFO));
				if (!enquiry)
					break;

				if (!ciParseEnquiry((const unsigned char *)data, len, *enquiry))
				{
					printf("[CI MMI] PROTOCOL: enquiry of %d bytes is not complete\n", len);
					free(enquiry);
					break;
				}
				printf("%d bytes text\n", len - 2);
				printf("enq-text: %s", enquiry->enquiryText);
				enquiry->slot = slot->slot;

				/* Send a message to Neutrino cam_menu handler */
				CA_MESSAGE *pMsg = (CA_MESSAGE *) malloc(sizeof(CA_MESSAGE));
				if (!pMsg)
				{
					free(enquiry);
					break;
				}
				memset(pMsg, 0, sizeof(CA_MESSAGE));

				pMsg->MsgId = CA_MESSAGE_MSG_MMI_REQ_INPUT;
				pMsg->SlotType = CA_SLOT_TYPE_CI;
				pMsg->Slot = slot->slot;
				pMsg->Flags = CA_MESSAGE_HAS_PARAM1_DATA;
				pMsg->Msg.Data[0] = (uint8_t *)enquiry;
				cCA::GetInstance()->SendMessage(pMsg);

				slot->mmiOpened = true;
			}
			break;
			case 0x09: /* menu last */
			case 0x0c: /* list last */
			{
				MMI_MENU_LIST_INFO *listInfo = (MMI_MENU_LIST_INFO *) malloc(sizeof(MMI_MENU_LIST_INFO));
				if (!listInfo)
					break;

				if (tag[2] == 0x09)
					printf("menu_last\n");
				else
					printf("list_last\n");

				if (!ciParseMenuList((const unsigned char *)data, len, *listInfo))
				{
					printf("[CI MMI] PROTOCOL: screen without a choice counter\n");
					free(listInfo);
					break;
				}
				listInfo->slot = slot->slot;

				/* Send a message to Neutrino cam_menu handler */
				CA_MESSAGE *pMsg = (CA_MESSAGE *) malloc(sizeof(CA_MESSAGE));
				if (!pMsg)
				{
					free(listInfo);
					break;
				}
				memset(pMsg, 0, sizeof(CA_MESSAGE));

				pMsg->MsgId = (tag[2] == 0x09) ? CA_MESSAGE_MSG_MMI_MENU : CA_MESSAGE_MSG_MMI_LIST;
				pMsg->SlotType = CA_SLOT_TYPE_CI;
				pMsg->Slot = slot->slot;
				pMsg->Flags = CA_MESSAGE_HAS_PARAM1_DATA;
				pMsg->Msg.Data[0] = (uint8_t *)listInfo;
				cCA::GetInstance()->SendMessage(pMsg);
			}
			break;
			default:
				break;
		}
	}
	return 0;
}

int eDVBCIMMISession::doAction()
{
	switch (state)
	{
		case stateStarted:
			state = stateIdle;
			break;
		case stateDisplayReply:
		{
			unsigned char tag[] = {0x9f, 0x88, 0x02};
			unsigned char data[] = {0x01, 0x01};
			sendAPDU(tag, data, 2);
			state = stateIdle;
			break;
		}
		case stateFakeOK:
		{
			unsigned char tag[] = {0x9f, 0x88, 0x0b};
			unsigned char data[] = {5};
			sendAPDU(tag, data, 1);
			state = stateIdle;
			break;
		}
		case stateIdle:
			break;
		default:
			break;
	}
	return 0;
}

int eDVBCIMMISession::stopMMI()
{
	printf("[CI MMI] eDVBCIMMISession::stopMMI()\n");

	unsigned char tag[] = {0x9f, 0x88, 0x00};
	unsigned char data[] = {0x00};
	sendAPDU(tag, data, 1);

	slot->mmiOpened = false;
	return 0;
}

int eDVBCIMMISession::answerText(int answer)
{
	printf("[CI MMI] eDVBCIMMISession::answerText(%d)\n", answer);

	unsigned char tag[] = {0x9f, 0x88, 0x0B};
	unsigned char data[] = {0x00};
	data[0] = answer & 0xff;
	sendAPDU(tag, data, 1);

	return 0;
}

int eDVBCIMMISession::answerEnq(char *answer, int len)
{
	printf("[CI MMI] eDVBCIMMISession::answerEnq(%d bytes)\n", len);

	unsigned char data[len + 1];
	data[0] = 0x01; // answer ok
	memcpy(data + 1, answer, len);

	unsigned char tag[] = {0x9f, 0x88, 0x08};
	sendAPDU(tag, data, len + 1);

	return 0;
}

int eDVBCIMMISession::cancelEnq()
{
	printf("[CI MMI] eDVBCIMMISession::cancelEnq()\n");

	unsigned char tag[] = {0x9f, 0x88, 0x08};
	unsigned char data[] = {0x00}; // canceled
	sendAPDU(tag, data, 1);
	slot->mmiOpened = false;

	return 0;
}

