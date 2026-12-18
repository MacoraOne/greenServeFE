#include "module.h"
#include <math.h>
static const GSNativeAPI *A;
static int get(GSValue*a,size_t n,size_t k,double*v){if(n<k)return 0;for(size_t i=0;i<k;i++){if(a[i].type!=V_NUMBER)return 0;v[i]=A->number_value(a[i]);if(!isfinite(v[i]))return 0;}return 1;}
static GSValue N(double x){return isfinite(x)?A->number(x):A->null();}
static GSValue info(GSValue*a,size_t n){(void)a;(void)n;GSValue o=A->object();A->object_set(&o,"name",A->string("gs_chemistry"));A->object_set(&o,"version",A->string("1.0.0"));A->object_set(&o,"scope",A->string("moles, molar mass, solutions, acid-base chemistry, gas laws, stoichiometry, thermochemistry, kinetics and electrochemistry"));return o;}
#define F(name,expr,k) static GSValue name(GSValue*a,size_t n){double v[k];if(!get(a,n,k,v))return A->null();return N(expr);}
F(moles,v[1]>0?v[0]/v[1]:NAN,2)
F(mass,v[0]*v[1],2)
F(particles,v[0]*6.02214076e23,1)
F(molarity,v[1]>0?v[0]/v[1]:NAN,2)
F(dilution,v[1]>0?v[0]*v[2]/v[1]:NAN,3)
F(massconc,v[1]>0?v[0]/v[1]:NAN,2)
F(molality,v[1]>0?v[0]/v[1]:NAN,2)
F(molefraction,v[1]>0&&v[0]>=0&&v[0]<=v[1]?v[0]/v[1]:NAN,2)
F(ppm,v[1]>0?v[0]*1e6/v[1]:NAN,2)
F(ph,v[0]>0?-log10(v[0]):NAN,1)
F(hydrogen,pow(10,-v[0]),1)
F(poh,v[0]>0?-log10(v[0]):NAN,1)
F(phfrompoh,14-v[0],1)
F(gasvolume,v[0]>=0&&v[1]>0&&v[2]>0?v[0]*8.31446261815324*v[2]/v[1]:NAN,3)
F(gasmoles,v[1]>0&&v[2]>0?v[0]*v[1]/(8.31446261815324*v[2]):NAN,3)
F(boyle,v[2]>0?v[0]*v[1]/v[2]:NAN,3)
F(charles,v[1]>0?v[0]*v[2]/v[1]:NAN,3)
F(combined,v[1]>0&&v[2]>0&&v[4]>0?v[0]*v[1]*v[4]/(v[2]*v[3]):NAN,5)
F(stoich,v[1]>0&&v[2]>0?v[0]*v[2]/v[1]:NAN,3)
F(yieldpct,v[1]>0?100*v[0]/v[1]:NAN,2)
F(reactionheat,v[0]*v[1],2)
F(gibbs,v[0]-v[1]*v[2],3)
F(half_life,v[1]>0?log(2)/v[1]:NAN,2)
F(remaining,v[0]>=0&&v[2]>=0?v[0]*exp(-v[1]*v[2]):NAN,3)
F(arrhenius,v[1]>0&&v[2]>0?v[0]*exp(-v[1]/(8.31446261815324*v[2])):NAN,3)
F(masspercent,v[1]>0?100*v[0]/v[1]:NAN,2)
F(stpvolume,v[0]*22.414,1)
F(nernst,v[2]>0&&v[3]>0?v[0]-(8.31446261815324*v[1])/(v[2]*96485.33212)*log(v[3]):NAN,4)
static GSValue constants(GSValue*a,size_t n){(void)a;(void)n;GSValue o=A->object();A->object_set(&o,"R",N(8.31446261815324));A->object_set(&o,"N_A",N(6.02214076e23));A->object_set(&o,"F",N(96485.33212));A->object_set(&o,"molar_volume_STP_L",N(22.414));A->object_set(&o,"pKw_at_25C",N(14));return o;}
GSValue greenServeFE_module_init(const GSNativeAPI*a){if(!a||a->abi_version!=GSFE_MODULE_ABI_VERSION)return (GSValue){0};A=a;GSValue m=A->object();
#define R(k,f) A->object_set(&m,k,A->native(f))
R("info",info);R("constants",constants);R("moles",moles);R("mass_from_moles",mass);R("particles_from_moles",particles);R("molarity",molarity);R("dilution_final_concentration",dilution);R("mass_concentration",massconc);R("molality",molality);R("mole_fraction",molefraction);R("ppm",ppm);R("ph",ph);R("hydrogen_ion_concentration",hydrogen);R("poh",poh);R("ph_from_poh",phfrompoh);R("ideal_gas_volume",gasvolume);R("ideal_gas_moles",gasmoles);R("boyle_volume",boyle);R("charles_volume",charles);R("combined_gas_volume",combined);R("stoichiometric_product_moles",stoich);R("percent_yield",yieldpct);R("reaction_heat",reactionheat);R("gibbs_free_energy",gibbs);R("first_order_half_life",half_life);R("first_order_remaining",remaining);R("arrhenius_rate_constant",arrhenius);R("mass_percent",masspercent);R("stp_gas_volume_liters",stpvolume);R("nernst_potential",nernst);
#undef R
return m;}
