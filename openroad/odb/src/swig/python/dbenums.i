// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2021-2025, The OpenROAD Authors

#define SWIG_PyUnicode_AsUTF8_Checked(target_cchar_p, obj_p) do {\
	target_cchar_p = PyUnicode_AsUTF8AndSize(obj_p, NULL); \
	if (target_cchar_p == nullptr) {\
		PyErr_Clear();\
		SWIG_exception_fail(SWIG_TypeError, "failed to represent input value as utf-8 string");\
	}\
} while(0)

%typemap(out) odb::dbOrientType, dbOrientType {
	PyObject *obj;
	if ($1.getValue() == odb::dbOrientType::Value::R0) {
		obj = PyUnicode_FromString("R0");
	} else if ($1.getValue() == odb::dbOrientType::Value::R90) {
		obj = PyUnicode_FromString("R90");
	} else if ($1.getValue() == odb::dbOrientType::Value::R180) {
		obj = PyUnicode_FromString("R180");
	} else if ($1.getValue() == odb::dbOrientType::Value::R270) {
		obj = PyUnicode_FromString("R270");
	} else if ($1.getValue() == odb::dbOrientType::Value::MY) {
		obj = PyUnicode_FromString("MY");
	} else if ($1.getValue() == odb::dbOrientType::Value::MYR90) {
		obj = PyUnicode_FromString("MYR90");
	} else if ($1.getValue() == odb::dbOrientType::Value::MX) {
		obj = PyUnicode_FromString("MX");
	} else if ($1.getValue() == odb::dbOrientType::Value::MXR90) {
		obj = PyUnicode_FromString("MXR90");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown orientation");
        }
	$result=obj;
}
%typemap(in) odb::dbOrientType, dbOrientType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "R0") == 0) {
		$1 = odb::dbOrientType::Value::R0;
	} else if (strcasecmp(str, "R90") == 0) {
		$1 = odb::dbOrientType::Value::R90;
	} else if (strcasecmp(str, "R180") == 0) {
		$1 = odb::dbOrientType::Value::R180;
	} else if (strcasecmp(str, "R270") == 0) {
		$1 = odb::dbOrientType::Value::R270;
	} else if (strcasecmp(str, "MY") == 0) {
		$1 = odb::dbOrientType::Value::MY;
	} else if (strcasecmp(str, "MYR90") == 0) {
		$1 = odb::dbOrientType::Value::MYR90;
	} else if (strcasecmp(str, "MX") == 0) {
		$1 = odb::dbOrientType::Value::MX;
	} else if (strcasecmp(str, "MXR90") == 0) {
		$1 = odb::dbOrientType::Value::MXR90;
        } else {
                SWIG_exception(SWIG_ValueError, "Unknown orientation");
	}
}
%typemap(typecheck,precedence=SWIG_TYPECHECK_POINTER) odb::dbOrientType, dbOrientType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "R0") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "R90") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "R180") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "R270") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "MY") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "MYR90") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "MX") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "MXR90") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbChip::ChipType, dbChip::ChipType {
	PyObject *obj;
	if ($1 == odb::dbChip::ChipType::DIE) {
		obj = PyUnicode_FromString("DIE");
	} else if ($1 == odb::dbChip::ChipType::RDL) {
		obj = PyUnicode_FromString("RDL");
	} else if ($1 == odb::dbChip::ChipType::IP) {
		obj = PyUnicode_FromString("IP");
	} else if ($1 == odb::dbChip::ChipType::SUBSTRATE) {
		obj = PyUnicode_FromString("SUBSTRATE");
	} else if ($1 == odb::dbChip::ChipType::HIER) {
		obj = PyUnicode_FromString("HIER");
	} else {
		SWIG_exception(SWIG_ValueError, "Unknown chip type");
  }
	$result=obj;
}
%typemap(in) odb::dbChip::ChipType, dbChip::ChipType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "DIE") == 0) {
		$1 = odb::dbChip::ChipType::DIE;
	} else if (strcasecmp(str, "RDL") == 0) {
		$1 = odb::dbChip::ChipType::RDL;
	} else if (strcasecmp(str, "IP") == 0) {
		$1 = odb::dbChip::ChipType::IP;
	} else if (strcasecmp(str, "SUBSTRATE") == 0) {
		$1 = odb::dbChip::ChipType::SUBSTRATE;
	} else if (strcasecmp(str, "HIER") == 0) {
		$1 = odb::dbChip::ChipType::HIER;
  } else {
  	SWIG_exception(SWIG_ValueError, "Unknown chip type");
	}
}
%typemap(typecheck) odb::dbChip::ChipType, dbChip::ChipType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "DIE") == 0) {
			found = true;
		} else if (strcasecmp(str, "RDL") == 0) {
			found = true;
		} else if (strcasecmp(str, "IP") == 0) {
			found = true;
		} else if (strcasecmp(str, "SUBSTRATE") == 0) {
			found = true;
		} else if (strcasecmp(str, "HIER") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbSigType, dbSigType {
	PyObject *obj;
	if ($1.getValue() == odb::dbSigType::Value::SIGNAL) {
		obj = PyUnicode_FromString("SIGNAL");
	} else if ($1.getValue() == odb::dbSigType::Value::POWER) {
		obj = PyUnicode_FromString("POWER");
	} else if ($1.getValue() == odb::dbSigType::Value::GROUND) {
		obj = PyUnicode_FromString("GROUND");
	} else if ($1.getValue() == odb::dbSigType::Value::CLOCK) {
		obj = PyUnicode_FromString("CLOCK");
	} else if ($1.getValue() == odb::dbSigType::Value::ANALOG) {
		obj = PyUnicode_FromString("ANALOG");
	} else if ($1.getValue() == odb::dbSigType::Value::RESET) {
		obj = PyUnicode_FromString("RESET");
	} else if ($1.getValue() == odb::dbSigType::Value::SCAN) {
		obj = PyUnicode_FromString("SCAN");
	} else if ($1.getValue() == odb::dbSigType::Value::TIEOFF) {
		obj = PyUnicode_FromString("TIEOFF");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown sigType");
        }
	$result=obj;
}
%typemap(in) odb::dbSigType, dbSigType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "SIGNAL") == 0) {
		$1 = odb::dbSigType::Value::SIGNAL;
	} else if (strcasecmp(str, "POWER") == 0) {
		$1 = odb::dbSigType::Value::POWER;
	} else if (strcasecmp(str, "GROUND") == 0) {
		$1 = odb::dbSigType::Value::GROUND;
	} else if (strcasecmp(str, "CLOCK") == 0) {
		$1 = odb::dbSigType::Value::CLOCK;
	} else if (strcasecmp(str, "ANALOG") == 0) {
		$1 = odb::dbSigType::Value::ANALOG;
	} else if (strcasecmp(str, "RESET") == 0) {
		$1 = odb::dbSigType::Value::RESET;
	} else if (strcasecmp(str, "SCAN") == 0) {
		$1 = odb::dbSigType::Value::SCAN;
	} else if (strcasecmp(str, "TIEOFF") == 0) {
		$1 = odb::dbSigType::Value::TIEOFF;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown sigType");
        }          
}
%typemap(typecheck) odb::dbSigType, dbSigType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "SIGNAL") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "POWER") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "GROUND") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "CLOCK") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ANALOG") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "RESET") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "SCAN") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "TIEOFF") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbIoType, dbIoType {
	PyObject *obj;
	if ($1.getValue() == odb::dbIoType::Value::INPUT) {
		obj = PyUnicode_FromString("INPUT");
	} else if ($1.getValue() == odb::dbIoType::Value::OUTPUT) {
		obj = PyUnicode_FromString("OUTPUT");
	} else if ($1.getValue() == odb::dbIoType::Value::INOUT) {
		obj = PyUnicode_FromString("INOUT");
	} else if ($1.getValue() == odb::dbIoType::Value::FEEDTHRU) {
		obj = PyUnicode_FromString("FEEDTHRU");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown ioType");
        }
	$result=obj;
}
%typemap(in) odb::dbIoType, dbIoType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "INPUT") == 0) {
		$1 = odb::dbIoType::Value::INPUT;
	} else if (strcasecmp(str, "OUTPUT") == 0) {
		$1 = odb::dbIoType::Value::OUTPUT;
	} else if (strcasecmp(str, "INOUT") == 0) {
		$1 = odb::dbIoType::Value::INOUT;
	} else if (strcasecmp(str, "FEEDTHRU") == 0) {
		$1 = odb::dbIoType::Value::FEEDTHRU;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown ioType");
        }          
}
%typemap(typecheck) odb::dbIoType, dbIoType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "INPUT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "OUTPUT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "INOUT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "FEEDTHRU") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}

%typemap(out) odb::dbMTermShapeType, dbMTermShapeType {
	PyObject *obj;
	if ($1.getValue() == odb::dbMTermShapeType::Value::NONE) {
		obj = PyUnicode_FromString("NONE");
	} else if ($1.getValue() == odb::dbMTermShapeType::Value::RING) {
		obj = PyUnicode_FromString("RING");
	} else if ($1.getValue() == odb::dbMTermShapeType::Value::FEEDTHRU) {
		obj = PyUnicode_FromString("FEEDTHRU");
	} else if ($1.getValue() == odb::dbMTermShapeType::Value::ABUTMENT) {
		obj = PyUnicode_FromString("ABUTMENT");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown ioType");
        }
	$result=obj;
}
%typemap(in) odb::dbMTermShapeType, dbMTermShapeType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "NONE") == 0) {
		$1 = odb::dbMTermShapeType::Value::NONE;
	} else if (strcasecmp(str, "RING") == 0) {
		$1 = odb::dbMTermShapeType::Value::RING;
	} else if (strcasecmp(str, "FEEDTHRU") == 0) {
		$1 = odb::dbMTermShapeType::Value::FEEDTHRU;
	} else if (strcasecmp(str, "ABUTMENT") == 0) {
		$1 = odb::dbMTermShapeType::Value::ABUTMENT;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown ioType");
        }          
}
%typemap(typecheck) odb::dbMTermShapeType, dbMTermShapeType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "NONE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "RING") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "FEEDTHRU") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ABUTMENT") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbPlacementStatus, dbPlacementStatus {
	PyObject *obj;
	if ($1.getValue() == odb::dbPlacementStatus::Value::NONE) {
		obj = PyUnicode_FromString("NONE");
	} else if ($1.getValue() == odb::dbPlacementStatus::Value::UNPLACED) {
		obj = PyUnicode_FromString("UNPLACED");
	} else if ($1.getValue() == odb::dbPlacementStatus::Value::SUGGESTED) {
		obj = PyUnicode_FromString("SUGGESTED");
	} else if ($1.getValue() == odb::dbPlacementStatus::Value::PLACED) {
		obj = PyUnicode_FromString("PLACED");
	} else if ($1.getValue() == odb::dbPlacementStatus::Value::LOCKED) {
		obj = PyUnicode_FromString("LOCKED");
	} else if ($1.getValue() == odb::dbPlacementStatus::Value::FIRM) {
		obj = PyUnicode_FromString("FIRM");
	} else if ($1.getValue() == odb::dbPlacementStatus::Value::COVER) {
		obj = PyUnicode_FromString("COVER");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown placement status");
        }
	$result=obj;
}
%typemap(in) odb::dbPlacementStatus, dbPlacementStatus {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "NONE") == 0) {
		$1 = odb::dbPlacementStatus::Value::NONE;
	} else if (strcasecmp(str, "UNPLACED") == 0) {
		$1 = odb::dbPlacementStatus::Value::UNPLACED;
	} else if (strcasecmp(str, "SUGGESTED") == 0) {
		$1 = odb::dbPlacementStatus::Value::SUGGESTED;
	} else if (strcasecmp(str, "PLACED") == 0) {
		$1 = odb::dbPlacementStatus::Value::PLACED;
	} else if (strcasecmp(str, "LOCKED") == 0) {
		$1 = odb::dbPlacementStatus::Value::LOCKED;
	} else if (strcasecmp(str, "FIRM") == 0) {
		$1 = odb::dbPlacementStatus::Value::FIRM;
	} else if (strcasecmp(str, "COVER") == 0) {
		$1 = odb::dbPlacementStatus::Value::COVER;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown placement status");
        }          
}
%typemap(typecheck) odb::dbPlacementStatus, dbPlacementStatus {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "NONE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "UNPLACED") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "SUGGESTED") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PLACED") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "LOCKED") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "FIRM") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "COVER") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbMasterType, dbMasterType {
	PyObject *obj;
	if ($1.getValue() == odb::dbMasterType::Value::COVER) {
		obj = PyUnicode_FromString("COVER");
	} else if ($1.getValue() == odb::dbMasterType::Value::COVER_BUMP) {
		obj = PyUnicode_FromString("COVER_BUMP");
	} else if ($1.getValue() == odb::dbMasterType::Value::RING) {
		obj = PyUnicode_FromString("RING");
	} else if ($1.getValue() == odb::dbMasterType::Value::BLOCK) {
		obj = PyUnicode_FromString("BLOCK");
	} else if ($1.getValue() == odb::dbMasterType::Value::BLOCK_BLACKBOX) {
		obj = PyUnicode_FromString("BLOCK_BLACKBOX");
	} else if ($1.getValue() == odb::dbMasterType::Value::BLOCK_SOFT) {
		obj = PyUnicode_FromString("BLOCK_SOFT");
	} else if ($1.getValue() == odb::dbMasterType::Value::PAD) {
		obj = PyUnicode_FromString("PAD");
	} else if ($1.getValue() == odb::dbMasterType::Value::PAD_INPUT) {
		obj = PyUnicode_FromString("PAD_INPUT");
	} else if ($1.getValue() == odb::dbMasterType::Value::PAD_OUTPUT) {
		obj = PyUnicode_FromString("PAD_OUTPUT");
	} else if ($1.getValue() == odb::dbMasterType::Value::PAD_INOUT) {
		obj = PyUnicode_FromString("PAD_INOUT");
	} else if ($1.getValue() == odb::dbMasterType::Value::PAD_POWER) {
		obj = PyUnicode_FromString("PAD_POWER");
	} else if ($1.getValue() == odb::dbMasterType::Value::PAD_SPACER) {
		obj = PyUnicode_FromString("PAD_SPACER");
	} else if ($1.getValue() == odb::dbMasterType::Value::PAD_AREAIO) {
		obj = PyUnicode_FromString("PAD_AREAIO");
	} else if ($1.getValue() == odb::dbMasterType::Value::CORE) {
		obj = PyUnicode_FromString("CORE");
	} else if ($1.getValue() == odb::dbMasterType::Value::CORE_FEEDTHRU) {
		obj = PyUnicode_FromString("CORE_FEEDTHRU");
	} else if ($1.getValue() == odb::dbMasterType::Value::CORE_TIEHIGH) {
		obj = PyUnicode_FromString("CORE_TIEHIGH");
	} else if ($1.getValue() == odb::dbMasterType::Value::CORE_TIELOW) {
		obj = PyUnicode_FromString("CORE_TIELOW");
	} else if ($1.getValue() == odb::dbMasterType::Value::CORE_SPACER) {
		obj = PyUnicode_FromString("CORE_SPACER");
	} else if ($1.getValue() == odb::dbMasterType::Value::CORE_ANTENNACELL) {
		obj = PyUnicode_FromString("CORE_ANTENNACELL");
	} else if ($1.getValue() == odb::dbMasterType::Value::CORE_WELLTAP) {
		obj = PyUnicode_FromString("CORE_WELLTAP");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP) {
		obj = PyUnicode_FromString("ENDCAP");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_PRE) {
		obj = PyUnicode_FromString("ENDCAP_PRE");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_POST) {
		obj = PyUnicode_FromString("ENDCAP_POST");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_TOPLEFT) {
		obj = PyUnicode_FromString("ENDCAP_TOPLEFT");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_TOPRIGHT) {
		obj = PyUnicode_FromString("ENDCAP_TOPRIGHT");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_BOTTOMLEFT) {
		obj = PyUnicode_FromString("ENDCAP_BOTTOMLEFT");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_BOTTOMRIGHT) {
		obj = PyUnicode_FromString("ENDCAP_BOTTOMRIGHT");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_BOTTOMEDGE) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_BOTTOMEDGE");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_TOPEDGE) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_TOPEDGE");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_RIGHTEDGE) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_RIGHTEDGE");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_LEFTEDGE) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_LEFTEDGE");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_RIGHTBOTTOMEDGE) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_RIGHTBOTTOMEDGE");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_LEFTBOTTOMEDGE) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_LEFTBOTTOMEDGE");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_RIGHTTOPEDGE) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_RIGHTTOPEDGE");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_LEFTTOPEDGE) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_LEFTTOPEDGE");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_RIGHTBOTTOMCORNER) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_RIGHTBOTTOMCORNER");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_LEFTBOTTOMCORNER) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_LEFTBOTTOMCORNER");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_RIGHTTOPCORNER) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_RIGHTTOPCORNER");
	} else if ($1.getValue() == odb::dbMasterType::Value::ENDCAP_LEF58_LEFTTOPCORNER) {
		obj = PyUnicode_FromString("ENDCAP_LEF58_LEFTTOPCORNER");
	} else {
        SWIG_exception(SWIG_ValueError, "Unknown master type");
    }
	$result=obj;
}
%typemap(in) odb::dbMasterType, dbMasterType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "COVER") == 0) {
		$1 = odb::dbMasterType::Value::COVER;
	} else if (strcasecmp(str, "COVER_BUMP") == 0) {
		$1 = odb::dbMasterType::Value::COVER_BUMP;
	} else if (strcasecmp(str, "RING") == 0) {
		$1 = odb::dbMasterType::Value::RING;
	} else if (strcasecmp(str, "BLOCK") == 0) {
		$1 = odb::dbMasterType::Value::BLOCK;
	} else if (strcasecmp(str, "BLOCK_BLACKBOX") == 0) {
		$1 = odb::dbMasterType::Value::BLOCK_BLACKBOX;
	} else if (strcasecmp(str, "BLOCK_SOFT") == 0) {
		$1 = odb::dbMasterType::Value::BLOCK_SOFT;
	} else if (strcasecmp(str, "PAD") == 0) {
		$1 = odb::dbMasterType::Value::PAD;
	} else if (strcasecmp(str, "PAD_INPUT") == 0) {
		$1 = odb::dbMasterType::Value::PAD_INPUT;
	} else if (strcasecmp(str, "PAD_OUTPUT") == 0) {
		$1 = odb::dbMasterType::Value::PAD_OUTPUT;
	} else if (strcasecmp(str, "PAD_INOUT") == 0) {
		$1 = odb::dbMasterType::Value::PAD_INOUT;
	} else if (strcasecmp(str, "PAD_POWER") == 0) {
		$1 = odb::dbMasterType::Value::PAD_POWER;
	} else if (strcasecmp(str, "PAD_SPACER") == 0) {
		$1 = odb::dbMasterType::Value::PAD_SPACER;
	} else if (strcasecmp(str, "PAD_AREAIO") == 0) {
		$1 = odb::dbMasterType::Value::PAD_AREAIO;
	} else if (strcasecmp(str, "CORE") == 0) {
		$1 = odb::dbMasterType::Value::CORE;
	} else if (strcasecmp(str, "CORE_FEEDTHRU") == 0) {
		$1 = odb::dbMasterType::Value::CORE_FEEDTHRU;
	} else if (strcasecmp(str, "CORE_TIEHIGH") == 0) {
		$1 = odb::dbMasterType::Value::CORE_TIEHIGH;
	} else if (strcasecmp(str, "CORE_TIELOW") == 0) {
		$1 = odb::dbMasterType::Value::CORE_TIELOW;
	} else if (strcasecmp(str, "CORE_SPACER") == 0) {
		$1 = odb::dbMasterType::Value::CORE_SPACER;
	} else if (strcasecmp(str, "CORE_ANTENNACELL") == 0) {
		$1 = odb::dbMasterType::Value::CORE_ANTENNACELL;
	} else if (strcasecmp(str, "CORE_WELLTAP") == 0) {
		$1 = odb::dbMasterType::Value::CORE_WELLTAP;
	} else if (strcasecmp(str, "ENDCAP") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP;
	} else if (strcasecmp(str, "ENDCAP_PRE") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_PRE;
	} else if (strcasecmp(str, "ENDCAP_POST") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_POST;
	} else if (strcasecmp(str, "ENDCAP_TOPLEFT") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_TOPLEFT;
	} else if (strcasecmp(str, "ENDCAP_TOPRIGHT") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_TOPRIGHT;
	} else if (strcasecmp(str, "ENDCAP_BOTTOMLEFT") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_BOTTOMLEFT;
	} else if (strcasecmp(str, "ENDCAP_BOTTOMRIGHT") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_BOTTOMRIGHT;
	} else if (strcasecmp(str, "ENDCAP_LEF58_BOTTOMEDGE") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_BOTTOMEDGE;
	} else if (strcasecmp(str, "ENDCAP_LEF58_TOPEDGE") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_TOPEDGE;
	} else if (strcasecmp(str, "ENDCAP_LEF58_RIGHTEDGE") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_RIGHTEDGE;
	} else if (strcasecmp(str, "ENDCAP_LEF58_LEFTEDGE") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_LEFTEDGE;
	} else if (strcasecmp(str, "ENDCAP_LEF58_RIGHTBOTTOMEDGE") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_RIGHTBOTTOMEDGE;
	} else if (strcasecmp(str, "ENDCAP_LEF58_LEFTBOTTOMEDGE") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_LEFTBOTTOMEDGE;
	} else if (strcasecmp(str, "ENDCAP_LEF58_RIGHTTOPEDGE") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_RIGHTTOPEDGE;
	} else if (strcasecmp(str, "ENDCAP_LEF58_LEFTTOPEDGE") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_LEFTTOPEDGE;
	} else if (strcasecmp(str, "ENDCAP_LEF58_RIGHTBOTTOMCORNER") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_RIGHTBOTTOMCORNER;
	} else if (strcasecmp(str, "ENDCAP_LEF58_LEFTBOTTOMCORNER") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_LEFTBOTTOMCORNER;
	} else if (strcasecmp(str, "ENDCAP_LEF58_RIGHTTOPCORNER") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_RIGHTTOPCORNER;
	} else if (strcasecmp(str, "ENDCAP_LEF58_LEFTTOPCORNER") == 0) {
		$1 = odb::dbMasterType::Value::ENDCAP_LEF58_LEFTTOPCORNER;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown master type");
        }          
}
%typemap(typecheck) odb::dbMasterType, dbMasterType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "COVER") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "COVER_BUMP") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "RING") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BLOCK") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BLOCK_BLACKBOX") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BLOCK_SOFT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PAD") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PAD_INPUT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PAD_OUTPUT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PAD_INOUT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PAD_POWER") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PAD_SPACER") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PAD_AREAIO") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "CORE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "CORE_FEEDTHRU") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "CORE_TIEHIGH") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "CORE_TIELOW") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "CORE_SPACER") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "CORE_ANTENNACELL") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "CORE_WELLTAP") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_PRE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_POST") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_TOPLEFT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_TOPRIGHT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_BOTTOMLEFT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_BOTTOMRIGHT") == 0) {
			found = true;
		}   else if (strcasecmp(str, "ENDCAP_LEF58_BOTTOMEDGE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_LEF58_TOPEDGE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_LEF58_RIGHTEDGE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_LEF58_LEFTEDGE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_LEF58_RIGHTBOTTOMEDGE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_LEF58_LEFTBOTTOMEDGE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_LEF58_RIGHTTOPEDGE") == 0) {
			found = true;
		}	else if (strcasecmp(str, "ENDCAP_LEF58_LEFTTOPEDGE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_LEF58_RIGHTBOTTOMCORNER") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ENDCAP_LEF58_LEFTBOTTOMCORNER") == 0) {
			found = true;
		}	else if (strcasecmp(str, "ENDCAP_LEF58_RIGHTTOPCORNER") == 0) {
			found = true;
		}	else if (strcasecmp(str, "ENDCAP_LEF58_LEFTTOPCORNER") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbTechLayerType, dbTechLayerType {
	PyObject *obj;
	if ($1.getValue() == odb::dbTechLayerType::Value::ROUTING) {
		obj = PyUnicode_FromString("ROUTING");
	} else if ($1.getValue() == odb::dbTechLayerType::Value::CUT) {
		obj = PyUnicode_FromString("CUT");
	} else if ($1.getValue() == odb::dbTechLayerType::Value::MASTERSLICE) {
		obj = PyUnicode_FromString("MASTERSLICE");
	} else if ($1.getValue() == odb::dbTechLayerType::Value::OVERLAP) {
		obj = PyUnicode_FromString("OVERLAP");
	} else if ($1.getValue() == odb::dbTechLayerType::Value::IMPLANT) {
		obj = PyUnicode_FromString("IMPLANT");
	} else if ($1.getValue() == odb::dbTechLayerType::Value::NONE) {
		obj = PyUnicode_FromString("NONE");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown layer type");
        }
	$result=obj;
}
%typemap(in) odb::dbTechLayerType, dbTechLayerType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "ROUTING") == 0) {
		$1 = odb::dbTechLayerType::Value::ROUTING;
	} else if (strcasecmp(str, "CUT") == 0) {
		$1 = odb::dbTechLayerType::Value::CUT;
	} else if (strcasecmp(str, "MASTERSLICE") == 0) {
		$1 = odb::dbTechLayerType::Value::MASTERSLICE;
	} else if (strcasecmp(str, "OVERLAP") == 0) {
		$1 = odb::dbTechLayerType::Value::OVERLAP;
	} else if (strcasecmp(str, "IMPLANT") == 0) {
		$1 = odb::dbTechLayerType::Value::IMPLANT;
	} else if (strcasecmp(str, "NONE") == 0) {
		$1 = odb::dbTechLayerType::Value::NONE;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown layer type");
        }          
}
%typemap(typecheck) odb::dbTechLayerType, dbTechLayerType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "ROUTING") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "CUT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "MASTERSLICE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "OVERLAP") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "IMPLANT") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "NONE") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbTechLayerDir, dbTechLayerDir {
	PyObject *obj;
	if ($1.getValue() == odb::dbTechLayerDir::Value::NONE) {
		obj = PyUnicode_FromString("NONE");
	} else if ($1.getValue() == odb::dbTechLayerDir::Value::HORIZONTAL) {
		obj = PyUnicode_FromString("HORIZONTAL");
	} else if ($1.getValue() == odb::dbTechLayerDir::Value::VERTICAL) {
		obj = PyUnicode_FromString("VERTICAL");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown layer dir");
        }
	$result=obj;
}
%typemap(in) odb::dbTechLayerDir, dbTechLayerDir {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "NONE") == 0) {
		$1 = odb::dbTechLayerDir::Value::NONE;
	} else if (strcasecmp(str, "HORIZONTAL") == 0) {
		$1 = odb::dbTechLayerDir::Value::HORIZONTAL;
	} else if (strcasecmp(str, "VERTICAL") == 0) {
		$1 = odb::dbTechLayerDir::Value::VERTICAL;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown layer dir");
        }          
}
%typemap(typecheck) odb::dbTechLayerDir, dbTechLayerDir {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "NONE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "HORIZONTAL") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "VERTICAL") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbRowDir, dbRowDir {
	PyObject *obj;
	if ($1.getValue() == odb::dbRowDir::Value::HORIZONTAL) {
		obj = PyUnicode_FromString("HORIZONTAL");
	} else if ($1.getValue() == odb::dbRowDir::Value::VERTICAL) {
		obj = PyUnicode_FromString("VERTICAL");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown row dir");
        }
	$result=obj;
}
%typemap(in) odb::dbRowDir, dbRowDir {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "HORIZONTAL") == 0) {
		$1 = odb::dbRowDir::Value::HORIZONTAL;
	} else if (strcasecmp(str, "VERTICAL") == 0) {
		$1 = odb::dbRowDir::Value::VERTICAL;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown row dir");
        }          
}
%typemap(typecheck) odb::dbRowDir, dbRowDir {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "HORIZONTAL") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "VERTICAL") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbBoxOwner, dbBoxOwner {
	PyObject *obj;
	if ($1.getValue() == odb::dbBoxOwner::Value::UNKNOWN) {
		obj = PyUnicode_FromString("UNKNOWN");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::BLOCK) {
		obj = PyUnicode_FromString("BLOCK");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::INST) {
		obj = PyUnicode_FromString("INST");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::BTERM) {
		obj = PyUnicode_FromString("BTERM");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::VIA) {
		obj = PyUnicode_FromString("VIA");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::OBSTRUCTION) {
		obj = PyUnicode_FromString("OBSTRUCTION");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::SWIRE) {
		obj = PyUnicode_FromString("SWIRE");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::BLOCKAGE) {
		obj = PyUnicode_FromString("BLOCKAGE");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::MASTER) {
		obj = PyUnicode_FromString("MASTER");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::MPIN) {
		obj = PyUnicode_FromString("MPIN");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::TECH_VIA) {
		obj = PyUnicode_FromString("TECH_VIA");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::REGION) {
		obj = PyUnicode_FromString("REGION");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::BPIN) {
		obj = PyUnicode_FromString("BPIN");
	} else if ($1.getValue() == odb::dbBoxOwner::Value::PBOX) {
		obj = PyUnicode_FromString("PBOX");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown box owner");
        }
	$result=obj;
}
%typemap(in) odb::dbBoxOwner, dbBoxOwner {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "UNKNOWN") == 0) {
		$1 = odb::dbBoxOwner::Value::UNKNOWN;
	} else if (strcasecmp(str, "BLOCK") == 0) {
		$1 = odb::dbBoxOwner::Value::BLOCK;
	} else if (strcasecmp(str, "INST") == 0) {
		$1 = odb::dbBoxOwner::Value::INST;
	} else if (strcasecmp(str, "BTERM") == 0) {
		$1 = odb::dbBoxOwner::Value::BTERM;
	} else if (strcasecmp(str, "VIA") == 0) {
		$1 = odb::dbBoxOwner::Value::VIA;
	} else if (strcasecmp(str, "OBSTRUCTION") == 0) {
		$1 = odb::dbBoxOwner::Value::OBSTRUCTION;
	} else if (strcasecmp(str, "SWIRE") == 0) {
		$1 = odb::dbBoxOwner::Value::SWIRE;
	} else if (strcasecmp(str, "BLOCKAGE") == 0) {
		$1 = odb::dbBoxOwner::Value::BLOCKAGE;
	} else if (strcasecmp(str, "MASTER") == 0) {
		$1 = odb::dbBoxOwner::Value::MASTER;
	} else if (strcasecmp(str, "MPIN") == 0) {
		$1 = odb::dbBoxOwner::Value::MPIN;
	} else if (strcasecmp(str, "TECH_VIA") == 0) {
		$1 = odb::dbBoxOwner::Value::TECH_VIA;
	} else if (strcasecmp(str, "REGION") == 0) {
		$1 = odb::dbBoxOwner::Value::REGION;
	} else if (strcasecmp(str, "BPIN") == 0) {
		$1 = odb::dbBoxOwner::Value::BPIN;
	} else if (strcasecmp(str, "PBOX") == 0) {
		$1 = odb::dbBoxOwner::Value::PBOX;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown box owner");
        }          
}
%typemap(typecheck) odb::dbBoxOwner, dbBoxOwner {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "UNKNOWN") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BLOCK") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "INST") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BTERM") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "VIA") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "OBSTRUCTION") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "SWIRE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BLOCKAGE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "MASTER") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "MPIN") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "TECH_VIA") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "REGION") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BPIN") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PBOX") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbPolygonOwner, dbPolygonOwner {
	PyObject *obj;
	if ($1.getValue() == odb::dbPolygonOwner::Value::UNKNOWN) {
		obj = PyUnicode_FromString("UNKNOWN");
	} else if ($1.getValue() == odb::dbPolygonOwner::Value::BPIN) {
		obj = PyUnicode_FromString("BPIN");
	} else if ($1.getValue() == odb::dbPolygonOwner::Value::OBSTRUCTION) {
		obj = PyUnicode_FromString("OBSTRUCTION");
	} else if ($1.getValue() == odb::dbPolygonOwner::Value::SWIRE) {
		obj = PyUnicode_FromString("SWIRE");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown polygon owner");
        }
	$result=obj;
}
%typemap(in) odb::dbPolygonOwner, dbPolygonOwner {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "UNKNOWN") == 0) {
		$1 = odb::dbPolygonOwner::Value::UNKNOWN;
	} else if (strcasecmp(str, "BPIN") == 0) {
		$1 = odb::dbPolygonOwner::Value::BPIN;
	} else if (strcasecmp(str, "OBSTRUCTION") == 0) {
		$1 = odb::dbPolygonOwner::Value::OBSTRUCTION;
	} else if (strcasecmp(str, "SWIRE") == 0) {
		$1 = odb::dbPolygonOwner::Value::SWIRE;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown polygon owner");
        }          
}
%typemap(typecheck) odb::dbPolygonOwner, dbPolygonOwner {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "UNKNOWN") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BPIN") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "OBSTRUCTION") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "SWIRE") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbWireType, dbWireType {
	PyObject *obj;
	if ($1.getValue() == odb::dbWireType::Value::NONE) {
		obj = PyUnicode_FromString("NONE");
	} else if ($1.getValue() == odb::dbWireType::Value::COVER) {
		obj = PyUnicode_FromString("COVER");
	} else if ($1.getValue() == odb::dbWireType::Value::FIXED) {
		obj = PyUnicode_FromString("FIXED");
	} else if ($1.getValue() == odb::dbWireType::Value::ROUTED) {
		obj = PyUnicode_FromString("ROUTED");
	} else if ($1.getValue() == odb::dbWireType::Value::SHIELD) {
		obj = PyUnicode_FromString("SHIELD");
	} else if ($1.getValue() == odb::dbWireType::Value::NOSHIELD) {
		obj = PyUnicode_FromString("NOSHIELD");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown wire type");
        }
	$result=obj;
}
%typemap(in) odb::dbWireType, dbWireType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "NONE") == 0) {
		$1 = odb::dbWireType::Value::NONE;
	} else if (strcasecmp(str, "COVER") == 0) {
		$1 = odb::dbWireType::Value::COVER;
	} else if (strcasecmp(str, "FIXED") == 0) {
		$1 = odb::dbWireType::Value::FIXED;
	} else if (strcasecmp(str, "ROUTED") == 0) {
		$1 = odb::dbWireType::Value::ROUTED;
	} else if (strcasecmp(str, "SHIELD") == 0) {
		$1 = odb::dbWireType::Value::SHIELD;
	} else if (strcasecmp(str, "NOSHIELD") == 0) {
		$1 = odb::dbWireType::Value::NOSHIELD;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown wire type");
        }
}
%typemap(typecheck,precedence=SWIG_TYPECHECK_POINTER) odb::dbWireType, dbWireType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "NONE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "COVER") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "FIXED") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ROUTED") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "SHIELD") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "NOSHIELD") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbWireShapeType, dbWireShapeType {
	PyObject *obj;
	if ($1.getValue() == odb::dbWireShapeType::Value::NONE) {
		obj = PyUnicode_FromString("NONE");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::RING) {
		obj = PyUnicode_FromString("RING");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::PADRING) {
		obj = PyUnicode_FromString("PADRING");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::BLOCKRING) {
		obj = PyUnicode_FromString("BLOCKRING");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::STRIPE) {
		obj = PyUnicode_FromString("STRIPE");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::FOLLOWPIN) {
		obj = PyUnicode_FromString("FOLLOWPIN");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::IOWIRE) {
		obj = PyUnicode_FromString("IOWIRE");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::COREWIRE) {
		obj = PyUnicode_FromString("COREWIRE");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::BLOCKWIRE) {
		obj = PyUnicode_FromString("BLOCKWIRE");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::BLOCKAGEWIRE) {
		obj = PyUnicode_FromString("BLOCKAGEWIRE");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::FILLWIRE) {
		obj = PyUnicode_FromString("FILLWIRE");
	} else if ($1.getValue() == odb::dbWireShapeType::Value::DRCFILL) {
		obj = PyUnicode_FromString("DRCFILL");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown shape type");
        }
	$result=obj;
}
%typemap(in) odb::dbWireShapeType, dbWireShapeType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "NONE") == 0) {
		$1 = odb::dbWireShapeType::Value::NONE;
	} else if (strcasecmp(str, "RING") == 0) {
		$1 = odb::dbWireShapeType::Value::RING;
	} else if (strcasecmp(str, "PADRING") == 0) {
		$1 = odb::dbWireShapeType::Value::PADRING;
	} else if (strcasecmp(str, "BLOCKRING") == 0) {
		$1 = odb::dbWireShapeType::Value::BLOCKRING;
	} else if (strcasecmp(str, "STRIPE") == 0) {
		$1 = odb::dbWireShapeType::Value::STRIPE;
	} else if (strcasecmp(str, "FOLLOWPIN") == 0) {
		$1 = odb::dbWireShapeType::Value::FOLLOWPIN;
	} else if (strcasecmp(str, "IOWIRE") == 0) {
		$1 = odb::dbWireShapeType::Value::IOWIRE;
	} else if (strcasecmp(str, "COREWIRE") == 0) {
		$1 = odb::dbWireShapeType::Value::COREWIRE;
	} else if (strcasecmp(str, "BLOCKWIRE") == 0) {
		$1 = odb::dbWireShapeType::Value::BLOCKWIRE;
	} else if (strcasecmp(str, "BLOCKAGEWIRE") == 0) {
		$1 = odb::dbWireShapeType::Value::BLOCKAGEWIRE;
	} else if (strcasecmp(str, "FILLWIRE") == 0) {
		$1 = odb::dbWireShapeType::Value::FILLWIRE;
	} else if (strcasecmp(str, "DRCFILL") == 0) {
		$1 = odb::dbWireShapeType::Value::DRCFILL;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown shape type");
        }          
}
%typemap(typecheck) odb::dbWireShapeType, dbWireShapeType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "NONE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "RING") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PADRING") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BLOCKRING") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "STRIPE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "FOLLOWPIN") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "IOWIRE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "COREWIRE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BLOCKWIRE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "BLOCKAGEWIRE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "FILLWIRE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "DRCFILL") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbSiteClass, dbSiteClass {
	PyObject *obj;
	if ($1.getValue() == odb::dbSiteClass::Value::NONE) {
		obj = PyUnicode_FromString("NONE");
	} else if ($1.getValue() == odb::dbSiteClass::Value::PAD) {
		obj = PyUnicode_FromString("PAD");
	} else if ($1.getValue() == odb::dbSiteClass::Value::CORE) {
		obj = PyUnicode_FromString("CORE");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown site class");
        }
	$result=obj;
}
%typemap(in) odb::dbSiteClass, dbSiteClass {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "NONE") == 0) {
		$1 = odb::dbSiteClass::Value::NONE;
	} else if (strcasecmp(str, "PAD") == 0) {
		$1 = odb::dbSiteClass::Value::PAD;
	} else if (strcasecmp(str, "CORE") == 0) {
		$1 = odb::dbSiteClass::Value::CORE;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown site class");
        }          
}
%typemap(typecheck) odb::dbSiteClass, dbSiteClass {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "NONE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "PAD") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "CORE") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbOnOffType, dbOnOffType {
	PyObject *obj;
	if ($1.getValue() == odb::dbOnOffType::Value::OFF) {
		obj = PyUnicode_FromString("OFF");
	} else if ($1.getValue() == odb::dbOnOffType::Value::ON) {
		obj = PyUnicode_FromString("ON");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown on off type");
        }
	$result=obj;
}
%typemap(in) odb::dbOnOffType, dbOnOffType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "OFF") == 0) {
		$1 = odb::dbOnOffType::Value::OFF;
	} else if (strcasecmp(str, "ON") == 0) {
		$1 = odb::dbOnOffType::Value::ON;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown on off type");
        }          
}
%typemap(typecheck) odb::dbOnOffType, dbOnOffType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "OFF") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ON") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbClMeasureType, dbClMeasureType {
	PyObject *obj;
	if ($1.getValue() == odb::dbClMeasureType::Value::EUCLIDEAN) {
		obj = PyUnicode_FromString("EUCLIDEAN");
	} else if ($1.getValue() == odb::dbClMeasureType::Value::MAXXY) {
		obj = PyUnicode_FromString("MAXXY");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown cl measure");
        }
	$result=obj;
}
%typemap(in) odb::dbClMeasureType, dbClMeasureType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "EUCLIDEAN") == 0) {
		$1 = odb::dbClMeasureType::Value::EUCLIDEAN;
	} else if (strcasecmp(str, "MAXXY") == 0) {
		$1 = odb::dbClMeasureType::Value::MAXXY;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown cl measure");
        }          
}
%typemap(typecheck) odb::dbClMeasureType, dbClMeasureType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "EUCLIDEAN") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "MAXXY") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbJournalEntryType, dbJournalEntryType {
	PyObject *obj;
	if ($1.getValue() == odb::dbJournalEntryType::Value::NONE) {
		obj = PyUnicode_FromString("NONE");
	} else if ($1.getValue() == odb::dbJournalEntryType::Value::OWNER) {
		obj = PyUnicode_FromString("OWNER");
	} else if ($1.getValue() == odb::dbJournalEntryType::Value::ADD) {
		obj = PyUnicode_FromString("ADD");
	} else if ($1.getValue() == odb::dbJournalEntryType::Value::DESTROY) {
		obj = PyUnicode_FromString("DESTROY");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown journal entry");
        }
	$result=obj;
}
%typemap(in) odb::dbJournalEntryType, dbJournalEntryType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "NONE") == 0) {
		$1 = odb::dbJournalEntryType::Value::NONE;
	} else if (strcasecmp(str, "OWNER") == 0) {
		$1 = odb::dbJournalEntryType::Value::OWNER;
	} else if (strcasecmp(str, "ADD") == 0) {
		$1 = odb::dbJournalEntryType::Value::ADD;
	} else if (strcasecmp(str, "DESTROY") == 0) {
		$1 = odb::dbJournalEntryType::Value::DESTROY;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown journal entry");
        }
}
%typemap(typecheck) odb::dbJournalEntryType, dbJournalEntryType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "NONE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "OWNER") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "ADD") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "DESTROY") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbDirection, dbDirection {
	PyObject *obj;
	if ($1.getValue() == odb::dbDirection::Value::NONE) {
		obj = PyUnicode_FromString("NONE");
	} else if ($1.getValue() == odb::dbDirection::Value::NORTH) {
		obj = PyUnicode_FromString("NORTH");
	} else if ($1.getValue() == odb::dbDirection::Value::EAST) {
		obj = PyUnicode_FromString("EAST");
	} else if ($1.getValue() == odb::dbDirection::Value::SOUTH) {
		obj = PyUnicode_FromString("SOUTH");
	} else if ($1.getValue() == odb::dbDirection::Value::WEST) {
		obj = PyUnicode_FromString("WEST");
	} else if ($1.getValue() == odb::dbDirection::Value::UP) {
		obj = PyUnicode_FromString("UP");
	} else if ($1.getValue() == odb::dbDirection::Value::DOWN) {
		obj = PyUnicode_FromString("DOWN");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown direction");
        }
	$result=obj;
}
%typemap(in) odb::dbDirection, dbDirection {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "NONE") == 0) {
		$1 = odb::dbDirection::Value::NONE;
	} else if (strcasecmp(str, "NORTH") == 0) {
		$1 = odb::dbDirection::Value::NORTH;
	} else if (strcasecmp(str, "EAST") == 0) {
		$1 = odb::dbDirection::Value::EAST;
	} else if (strcasecmp(str, "SOUTH") == 0) {
		$1 = odb::dbDirection::Value::SOUTH;
	} else if (strcasecmp(str, "WEST") == 0) {
		$1 = odb::dbDirection::Value::WEST;
	} else if (strcasecmp(str, "UP") == 0) {
		$1 = odb::dbDirection::Value::UP;
	} else if (strcasecmp(str, "DOWN") == 0) {
		$1 = odb::dbDirection::Value::DOWN;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown direction");
        }
}
%typemap(typecheck) odb::dbDirection, dbDirection {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "NONE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "NORTH") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "EAST") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "SOUTH") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "WEST") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "UP") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "DOWN") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbRegionType, dbRegionType {
	PyObject *obj;
	if ($1.getValue() == odb::dbRegionType::Value::INCLUSIVE) {
		obj = PyUnicode_FromString("INCLUSIVE");
	} else if ($1.getValue() == odb::dbRegionType::Value::EXCLUSIVE) {
		obj = PyUnicode_FromString("EXCLUSIVE");
	} else if ($1.getValue() == odb::dbRegionType::Value::SUGGESTED) {
		obj = PyUnicode_FromString("SUGGESTED");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown region type");
        }
	$result=obj;
}
%typemap(in) odb::dbRegionType, dbRegionType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "INCLUSIVE") == 0) {
		$1 = odb::dbRegionType::Value::INCLUSIVE;
	} else if (strcasecmp(str, "EXCLUSIVE") == 0) {
		$1 = odb::dbRegionType::Value::EXCLUSIVE;
	} else if (strcasecmp(str, "SUGGESTED") == 0) {
		$1 = odb::dbRegionType::Value::SUGGESTED;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown region type");
        }
}
%typemap(typecheck) odb::dbRegionType, dbRegionType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "INCLUSIVE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "EXCLUSIVE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "SUGGESTED") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbSourceType, dbSourceType {
	PyObject *obj;
	if ($1.getValue() == odb::dbSourceType::Value::NONE) {
		obj = PyUnicode_FromString("NONE");
	} else if ($1.getValue() == odb::dbSourceType::Value::NETLIST) {
		obj = PyUnicode_FromString("NETLIST");
	} else if ($1.getValue() == odb::dbSourceType::Value::DIST) {
		obj = PyUnicode_FromString("DIST");
	} else if ($1.getValue() == odb::dbSourceType::Value::USER) {
		obj = PyUnicode_FromString("USER");
	} else if ($1.getValue() == odb::dbSourceType::Value::TIMING) {
		obj = PyUnicode_FromString("TIMING");
	} else if ($1.getValue() == odb::dbSourceType::Value::TEST) {
		obj = PyUnicode_FromString("TEST");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown source type");
        }
	$result=obj;
}
%typemap(in) odb::dbSourceType, dbSourceType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "NONE") == 0) {
		$1 = odb::dbSourceType::Value::NONE;
	} else if (strcasecmp(str, "NETLIST") == 0) {
		$1 = odb::dbSourceType::Value::NETLIST;
	} else if (strcasecmp(str, "DIST") == 0) {
		$1 = odb::dbSourceType::Value::DIST;
	} else if (strcasecmp(str, "USER") == 0) {
		$1 = odb::dbSourceType::Value::USER;
	} else if (strcasecmp(str, "TIMING") == 0) {
		$1 = odb::dbSourceType::Value::TIMING;
	} else if (strcasecmp(str, "TEST") == 0) {
		$1 = odb::dbSourceType::Value::TEST;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown source type");
        }
}
%typemap(typecheck) odb::dbSourceType, dbSourceType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "NONE") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "NETLIST") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "DIST") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "USER") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "TIMING") == 0) {
			found = true;
		} 	else if (strcasecmp(str, "TEST") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbGroupType, dbGroupType {
	PyObject *obj;
	if ($1.getValue() == odb::dbGroupType::PHYSICAL_CLUSTER) {
		obj = PyUnicode_FromString("PHYSICAL_CLUSTER");
	} else if ($1.getValue() == odb::dbGroupType::VOLTAGE_DOMAIN) {
		obj = PyUnicode_FromString("VOLTAGE_DOMAIN");
	} else if ($1.getValue() == odb::dbGroupType::POWER_DOMAIN) {
		obj = PyUnicode_FromString("POWER_DOMAIN");
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown group type");
        }
	$result=obj;
}
%typemap(in) odb::dbGroupType, dbGroupType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "PHYSICAL_CLUSTER") == 0) {
               $1 = odb::dbGroupType::PHYSICAL_CLUSTER;
	} else if (strcasecmp(str, "VOLTAGE_DOMAIN") == 0) {
               $1 = odb::dbGroupType::VOLTAGE_DOMAIN;
	} else if (strcasecmp(str, "POWER_DOMAIN") == 0) {
               $1 = odb::dbGroupType::POWER_DOMAIN;
	} else {
                SWIG_exception(SWIG_ValueError, "Unknown group type");
        }
}
%typemap(typecheck) odb::dbGroupType, dbGroupType {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "PHYSICAL_CLUSTER") == 0) {
			found = true;
		} else if (strcasecmp(str, "VOLTAGE_DOMAIN") == 0) {
			found = true;
		} else if (strcasecmp(str, "POWER_DOMAIN") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(out) odb::dbTechLayerCutSpacingTableDefRule::LOOKUP_STRATEGY, dbTechLayerCutSpacingTableDefRule_LOOKUP_STRATEGY {
	PyObject *obj;
	switch ($1.getValue()) {
		case odb::dbTechLayerCutSpacingTableDefRule::LOOKUP_STRATEGY::FIRST:
			obj = PyUnicode_FromString("FIRST");
			break;
		case odb::dbTechLayerCutSpacingTableDefRule::LOOKUP_STRATEGY::SECOND:
			obj = PyUnicode_FromString("SECOND");
			break;
		case odb::dbTechLayerCutSpacingTableDefRule::LOOKUP_STRATEGY::MAX:
			obj = PyUnicode_FromString("MAX");
			break;
		default:
			obj = PyUnicode_FromString("MIN");
			break;
	}
	$result=obj;
}
%typemap(in) odb::dbTechLayerCutSpacingTableDefRule::LOOKUP_STRATEGY, dbTechLayerCutSpacingTableDefRule_LOOKUP_STRATEGY {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	if (strcasecmp(str, "FIRST") == 0) {
		$1 = odb::dbTechLayerCutSpacingTableDefRule::LOOKUP_STRATEGY::FIRST;
	} else if (strcasecmp(str, "SECOND") == 0) {
		$1 = odb::dbTechLayerCutSpacingTableDefRule::LOOKUP_STRATEGY::SECOND;
	} else if (strcasecmp(str, "MAX") == 0) {
		$1 = odb::dbTechLayerCutSpacingTableDefRule::LOOKUP_STRATEGY::MAX;
	} else {
		$1 = odb::dbTechLayerCutSpacingTableDefRule::LOOKUP_STRATEGY::MIN;
	}
}
%typemap(typecheck) odb::dbTechLayerCutSpacingTableDefRule::LOOKUP_STRATEGY, dbTechLayerCutSpacingTableDefRule_LOOKUP_STRATEGY {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
	bool found = false;
	if (str) {
		if (strcasecmp(str, "FIRST") == 0) {
			found = true;
		} else if (strcasecmp(str, "SECOND") == 0) {
			found = true;
		} else if (strcasecmp(str, "MAX") == 0) {
			found = true;
		} else if (strcasecmp(str, "MIN") == 0) {
			found = true;
		}
	}
	if (found) {
		$1 = 1;
	} else {
		$1 = 0;
	}
}
%typemap(in) const odb::Direction2D&, const Direction2D& {
	const char* str;
	SWIG_PyUnicode_AsUTF8_Checked(str, $input);
        // Typecasts are needed as swig messes up and uses a non-const ptr
        // even though it then casts it to const
	if (strcasecmp(str, "west") == 0 || strcasecmp(str, "left") == 0) {
          $1 = (Direction2D*) &odb::west;
	} else if (strcasecmp(str, "east") == 0
                   || strcasecmp(str, "right") == 0) {
          $1 = (Direction2D*) &odb::east;
	} else if (strcasecmp(str, "south") == 0
                   || strcasecmp(str, "bottom") == 0) {
          $1 = (Direction2D*) &odb::south;
	} else if (strcasecmp(str, "north") == 0
                   || strcasecmp(str, "top") == 0) {
          $1 = (Direction2D*) &odb::north;
        } else {
                SWIG_exception(SWIG_ValueError, "Unknown direction2d");
	}
}
