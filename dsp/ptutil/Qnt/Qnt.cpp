/*
FxSound
Copyright (C) 2025  FxSound LLC

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU Affero General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU Affero General Public License for more details.

You should have received a copy of the GNU Affero General Public License
along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/
#include "codedefs.h"

/* Standard includes */
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h> 

#include "mry.h"
#include "qnt.h"
#include "u_qnt.h"

// All dynamic control ranges are fixed (128 MIDI values, or no table
// for a real-to-long conversion). Reject a shape change instead of
// silently reallocating or writing past a previously allocated table.
qntHdlType *qntPrepare(PT_HANDLE **slot, CSlout *slout, int mode, int first, int count)
{
	if (!slot || (mode == QNT_REAL_TO_LONG ? count != 0 : count <= 0))
		return nullptr;
	auto *q = reinterpret_cast<qntHdlType *>(*slot);
	if (q) {
		if (q->in_out_mode != mode || q->array_size != count)
			return nullptr;
	} else {
		q = static_cast<qntHdlType *>(calloc(1, sizeof(*q)));
		if (!q)
			return nullptr;
		switch (mode) {
		case QNT_INT_TO_REAL:
			q->real_array = static_cast<realtype *>(calloc(count, sizeof(*q->real_array)));
			break;
		case QNT_INT_TO_LONG:
			q->long_array = static_cast<long *>(calloc(count, sizeof(*q->long_array)));
			break;
		case QNT_INT_TO_BOOST_CUT:
			q->filt_array = static_cast<filt2ndOrderBoostCutShelfFilterType *>(
				calloc(count, sizeof(*q->filt_array)));
			break;
		}
		if (count && !q->real_array && !q->long_array && !q->filt_array) {
			free(q);
			return nullptr;
		}
		q->in_out_mode = mode;
		q->array_size = count;
		*slot = reinterpret_cast<PT_HANDLE *>(q);
	}
	q->slout_hdl = slout;
	q->min_int_input = first;
	q->i_force_value_index = 0;
	q->half_delta = 0;
	return q;
}

/*
 * FUNCTION: qntFreeUp()
 * DESCRIPTION:
 *   Frees the passed qnt handle and sets to NULL.
 */
int PT_DECLSPEC qntFreeUp(PT_HANDLE **hpp_qnt)
{
	struct qntHdlType *cast_handle;

	cast_handle = (struct qntHdlType *)(*hpp_qnt);

	if (cast_handle == NULL)
		return(OKAY);

	/* Free the array */
	if (cast_handle->in_out_mode == QNT_INT_TO_INT)
	{
	   if (cast_handle->int_array != NULL)
	   {
	      free(cast_handle->int_array);
	   }
	}
	else if (cast_handle->in_out_mode == QNT_INT_TO_LONG)
	{
	   if (cast_handle->long_array != NULL)
	   {
	      free(cast_handle->long_array);
	   }
	}
	else if (cast_handle->in_out_mode == QNT_INT_TO_REAL)
	{
	   if (cast_handle->real_array != NULL)
	   {
	      free(cast_handle->real_array);
	   }
	}
	else if (cast_handle->in_out_mode == QNT_INT_TO_BOOST_CUT)
	{
	   if (cast_handle->filt_array != NULL)
	   {
	      free(cast_handle->filt_array);
	   }
	}

	free(cast_handle);

	*hpp_qnt = NULL;

	return(OKAY);
}

/*
 * FUNCTION: qntDump()
 * DESCRIPTION:
 *  Prints out handle to the screen.
 */
int PT_DECLSPEC qntDump(PT_HANDLE *hp_qnt)
{
	struct qntHdlType *cast_handle;
	char msg1[1024];
	int index;

	cast_handle = (struct qntHdlType *)hp_qnt;

	if (cast_handle == NULL || !cast_handle->slout_hdl)
		return(NOT_OKAY);
	
	cast_handle->slout_hdl->Message(FIRST_LINE, "QNT HDL:\n");	

    if (cast_handle->in_out_mode == QNT_INT_TO_INT)
    {
	   cast_handle->slout_hdl->Message(FIRST_LINE, "in_out_mode = QNT_INT_TO_INT\n");	
       for (index = 0; index < cast_handle->array_size; index++)
       {
	      snprintf(msg1, sizeof(msg1), "int_array[%d] = %d\n", index,
	              cast_handle->int_array[index]);
          cast_handle->slout_hdl->Message(FIRST_LINE, msg1);
       }
    } 
    
    if (cast_handle->in_out_mode == QNT_INT_TO_LONG)
    {
	   cast_handle->slout_hdl->Message(FIRST_LINE, "in_out_mode = QNT_INT_TO_LONG\n");	
       for (index = 0; index < cast_handle->array_size; index++)
       {
	      snprintf(msg1, sizeof(msg1), "long_array[%d] = %ld\n", index,
	              cast_handle->long_array[index]);	
          cast_handle->slout_hdl->Message(FIRST_LINE, msg1);
       }
    }
    
    if (cast_handle->in_out_mode == QNT_INT_TO_REAL)
    {
	   cast_handle->slout_hdl->Message(FIRST_LINE, "in_out_mode = QNT_INT_TO_REAL\n");	
       for (index = 0; index < cast_handle->array_size; index++)
       {
	      snprintf(msg1, sizeof(msg1), "real_array[%d] = %g\n", index,
	              cast_handle->real_array[index]);	
          cast_handle->slout_hdl->Message(FIRST_LINE, msg1);
       }
    }    

	return(OKAY);
}
