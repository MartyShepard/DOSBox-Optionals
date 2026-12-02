/*
 *  Copyright (C) 2002-2021  The DOSBox Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 */

#ifndef DOSBOX_BIOS_DISK_H
#define DOSBOX_BIOS_DISK_H

#include <stdio.h>
#ifndef DOSBOX_MEM_H
#include "mem.h"
#endif
#ifndef DOSBOX_DOS_INC_H
#include "dos_inc.h"
#endif
#ifndef DOSBOX_BIOS_H
#include "bios.h"
#endif


/* The Section handling Bios Disk Access */
#define BIOS_MAX_DISK 20

#define MAX_SWAPPABLE_DISKS 40
struct diskGeo {
	Bit32u ksize;  /* Size in kilobytes */
	Bit16u secttrack; /* Sectors per track */
	Bit16u headscyl;  /* Heads per cylinder */
	Bit16u cylcount;  /* Cylinders per side */
	Bit16u biosval;   /* Type to return from BIOS */
};
extern diskGeo DiskGeometryList[];

class imageDisk  {
public:
	enum IMAGE_TYPE {		
		ID_BASE=0,
		ID_EL_TORITO_FLOPPY
	};
	//int class_id;
	
	Bit8u Read_Sector(Bit32u head,Bit32u cylinder,Bit32u sector,void * data);
	Bit8u Write_Sector(Bit32u head,Bit32u cylinder,Bit32u sector,void * data);
	virtual Bit8u Read_AbsoluteSector(Bit32u sectnum, void * data);
	virtual Bit8u Write_AbsoluteSector(Bit32u sectnum, const void * data);
	
  
  
	/* INT13, IDE              ========================================================================= */	
	void Set_Reserved_Cylinders(Bitu resCyl);
	Bit32u Get_Reserved_Cylinders();
	/* INT13, IDE              ========================================================================= */	
	
	void Set_Geometry(Bit32u setHeads, Bit32u setCyl, Bit32u setSect, Bit32u setSectSize);
	void Get_Geometry(Bit32u * getHeads, Bit32u *getCyl, Bit32u *getSect, Bit32u *getSectSize);
	Bit8u GetBiosType(void);
	Bit32u getSectSize(void);
	imageDisk(FILE *imgFile, Bit8u *imgName, Bit32u imgSizeK, bool isHardDisk);
	~imageDisk() { if(diskimg != NULL) { fclose(diskimg); }	};

  IMAGE_TYPE class_id = ID_BASE;

	bool hardDrive = false;
  bool active    = false;
	FILE* diskimg  = NULL;
	Bit8u diskname[512];
	Bit8u floppytype;

	//Bit32u sector_size;
	//Bit32u heads,cylinders,sectors;	
  Bit32u sector_size  = 512;
  Bit32u heads        = 0;
	Bit32u cylinders    = 0;
  Bit32u sectors      = 0;
	Bit32u reserved_cylinders;      /* INT13, IDE              */		
	Bit64u current_fpos;	          /* DOSBox-MB IMGMAKE patch */
  Bit32u BootImageSize = 0;
  uint64_t diskSizeK = 0;

private:
	
	enum { NONE,READ,WRITE } last_action;
	volatile int refcount = 0;
public:
	int Addref() {
		return ++refcount;
	}
	int Release() {
		int ret = --refcount;
		if (ret < 0) {
			fprintf(stderr, "WARNING: imageDisk Release() changed refcount to %d\n", ret);
			abort();
		}
		if (ret == 0) delete this;
		return ret;
	}
};

void updateDPT(void);
void incrementFDD(void);


#define MAX_HDD_IMAGES 23
#define MAX_DISK_IMAGES (2 + MAX_HDD_IMAGES)

extern bool imageDiskChange[MAX_DISK_IMAGES];
extern imageDisk *imageDiskList[MAX_DISK_IMAGES];
extern imageDisk *diskSwap[MAX_SWAPPABLE_DISKS];
extern Bit32s swapPosition;
extern Bit16u imgDTASeg; /* Real memory location of temporary DTA pointer for fat image disk access */
extern RealPt imgDTAPtr; /* Real memory location of temporary DTA pointer for fat image disk access */
extern DOS_DTA *imgDTA;

void swapInDisks(void);
void swapInNextDisk(bool clicked, bool FLOPPY, bool CDROM);
bool getSwapRequest(void);

#ifndef __CDROM_INTERFACE__
  #include "../src/dos/cdrom.h"
#endif


  
/* C++ class implementing El Torito floppy emulation */
class imageDiskElToritoFloppy : public imageDisk {
public:

  /* Read_Sector and Write_Sector take care of geometry
     translation for us, then call the absolute versions.
     So, we override the absolute versions only       */
     
  Bit8u Read_AbsoluteSector(Bit32u sectnum, void * data) override {
    
    unsigned char buffer[2048];
    bool GetMSCDEXDrive(unsigned char drive_letter,CDROM_Interface **_cdrom);

    CDROM_Interface *src_drive=NULL;
    if (!GetMSCDEXDrive(CDROM_drive-'A',&src_drive))
      return 0x05;

    if (!src_drive->ReadSectorsHost(buffer, false, cdrom_sector_offset + (sectnum>>2)/*512 byte/sector to 2048 byte/sector conversion*/,1))
            return 0x05;

    memcpy(data, buffer + ( (sectnum & 3) * 512), 512);
    return 0x00;
    
  }
  
  Bit8u Write_AbsoluteSector(Bit32u sectnum, const void * data) override {
    (void)sectnum;  //UNUSED
    (void)data;     //UNUSED
    return 0x05;    /* fail, read only */
  }
  
  static Bit32u CalcDiskSizeK(unsigned char emu_type) {
    switch (emu_type) {
        case 1:  return 1200;   // 1.2 MB
        case 2:  return 1440;   // 1.44 MB
        case 3:  return 2880;   // 2.88 MB
        default: return 1440;   // sicherer Fallback
    }
  }

  imageDiskElToritoFloppy(unsigned char new_CDROM_drive,
                          unsigned long new_cdrom_sector_offset,
                          unsigned char floppy_emu_type):
                          /*imageDisk( FILE *imgFile   ,
                                    /* Bit8u *imgName  ,
                                    /* Bit32u imgSizeK ,
                                    /* bool isHardDisk )*/
                          imageDisk( (FILE  *) NULL,
                                     (Bit8u *)"El-Torito-Floppy",
                                     CalcDiskSizeK(floppy_emu_type),
                                     false), 
                          CDROM_drive(new_CDROM_drive),
                          cdrom_sector_offset(new_cdrom_sector_offset),
                          floppy_type(floppy_emu_type) {
                            
    diskimg     = NULL;
    sector_size = 512;
    class_id    = ID_EL_TORITO_FLOPPY;

    if (floppy_emu_type == 1) {
      /* 1.2MB */
      heads     = 2;
      cylinders = 80;
      sectors   = 15;    
    
    } else if (floppy_emu_type == 2) {
      /* 1.44MB */
      heads     = 2;
      cylinders = 80;
      sectors   = 18;  
    
    } else if (floppy_emu_type == 3) {
      /* 2.88MB */
      heads     = 2;
      cylinders = 80;
      sectors   = 36; /* FIXME: right? */
    
    } else {
      heads     = 2;
      cylinders = 69;
      sectors   = 14;
      LOG_MSG("BUG! Unsupported Floppy Emu Type in El Torito Floppy Object\n");
    }

    diskSizeK     = ((uint64_t)heads * cylinders * sectors * sector_size) / 1024;
        
    LOG_MSG("\nEl-Torito BootCD Floppy Size:\n"
            "  -                   Emu Type    = %d\n"
            "  -                   Sector Size = %d\n"
            "  -                   Sectors     = %d\n"
            "  -                   Heads       = %d\n"
            "  -                   Cylinders   = %d\n"
            "  -                   Format      = %d\n",
    floppy_emu_type, sector_size,sectors,heads,cylinders,CalcDiskSizeK(floppy_emu_type));
    
    LOG_MSG("El-Torito Floppy: Type=%u  %uK  %u/%u/%u\n",
            floppy_emu_type, (unsigned)diskSizeK, cylinders, heads, sectors);
            
    active    = true;
    
  }
  virtual ~imageDiskElToritoFloppy() {}

  unsigned char CDROM_drive;
  unsigned long cdrom_sector_offset;
  unsigned char floppy_type;
	std::string diskname = "";
};

#endif
