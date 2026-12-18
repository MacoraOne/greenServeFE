#include "module.h"
#include <math.h>
#include <float.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846264338327950288
#define G_CONST 6.67430e-11
#define C_LIGHT 299792458.0
#define H_PLANCK 6.62607015e-34
#define HBAR 1.054571817e-34
#define E_CHARGE 1.602176634e-19
#define M_ELECTRON 9.1093837015e-31
#define M_PROTON 1.67262192369e-27
#define K_BOLTZMANN 1.380649e-23
#define N_AVOGADRO 6.02214076e23
#define R_GAS 8.31446261815324
#define EPSILON_0 8.8541878128e-12
#define MU_0 1.25663706212e-6
#define G_STANDARD 9.80665
#define SIGMA_SB 5.670374419e-8
#define WIEN_B 2.897771955e-3
#define RYDBERG 1.0973731568160e7

static const GSNativeAPI *A;

static int arg(GSValue *a,size_t n,size_t i,double *x) {
    if(i>=n || a[i].type!=V_NUMBER) return 0;
    *x=A->number_value(a[i]);
    return isfinite(*x);
}
static int args(GSValue *a,size_t n,size_t k,double *v) {
    if(n<k) return 0;
    for(size_t i=0;i<k;i++) if(!arg(a,n,i,&v[i])) return 0;
    return 1;
}
static GSValue N(double x) { return isfinite(x)?A->number(x):A->null(); }
static GSValue obj(void) { return A->object(); }
static void setn(GSValue *o,const char *k,double x) { A->object_set(o,k,N(x)); }
static void sets(GSValue *o,const char *k,const char *s) { A->object_set(o,k,A->string(s)); }

#define F1(name,k,expr) static GSValue name(GSValue*a,size_t n){double v[k];if(!args(a,n,k,v))return A->null();return N(expr);}
#define F0(name,expr) static GSValue name(GSValue*a,size_t n){(void)a;(void)n;return N(expr);}

/* Metadata and constants */
static GSValue info(GSValue*a,size_t n) {
    (void)a;(void)n; GSValue o=obj();
    sets(&o,"name","gs_physics"); sets(&o,"version","1.0.1");
    sets(&o,"scope","School, university and research physics; mechanics, fluids, thermal physics, waves, optics, electricity, magnetism, relativity, quantum, atomic, nuclear, particle, astrophysics, materials, mathematical and computational physics");
    sets(&o,"units","SI unless a function explicitly states otherwise");
    sets(&o,"invalid_input","Returns null for invalid argument types, invalid domains, division by zero or non-finite results");
    return o;
}
static GSValue constants(GSValue*a,size_t n) {
    (void)a;(void)n; GSValue o=obj();
    setn(&o,"G",G_CONST);setn(&o,"c",C_LIGHT);setn(&o,"h",H_PLANCK);
    setn(&o,"hbar",HBAR);setn(&o,"e",E_CHARGE);setn(&o,"electron_mass",M_ELECTRON);
    setn(&o,"proton_mass",M_PROTON);setn(&o,"k_B",K_BOLTZMANN);
    setn(&o,"N_A",N_AVOGADRO);setn(&o,"R",R_GAS);setn(&o,"epsilon_0",EPSILON_0);
    setn(&o,"mu_0",MU_0);setn(&o,"g_standard",G_STANDARD);
    setn(&o,"sigma_SB",SIGMA_SB);setn(&o,"wien_b",WIEN_B);
    setn(&o,"rydberg",RYDBERG);setn(&o,"coulomb_k",1.0/(4.0*PI*EPSILON_0));
    setn(&o,"bohr_radius",5.29177210903e-11);setn(&o,"atomic_mass_unit",1.66053906660e-27);
    setn(&o,"faraday",N_AVOGADRO*E_CHARGE);setn(&o,"stefan_boltzmann",SIGMA_SB);
    return o;
}

/* A searchable, machine-readable catalogue retains symbolic equations and
 * physical properties even when they are not scalar numerical algorithms. */
static void formula(GSValue *a,const char *name,const char *domain,const char *equation,const char *variables,const char *units,const char *property) {
    GSValue o=obj();sets(&o,"name",name);sets(&o,"domain",domain);sets(&o,"equation",equation);
    sets(&o,"variables",variables);sets(&o,"units",units);sets(&o,"property",property);
    A->array_push(a,o);
}
static GSValue catalog(GSValue*a,size_t n) {
    (void)a;(void)n;GSValue x=A->array();
#define Q(n,d,e,v,u,p) formula(&x,n,d,e,v,u,p)
Q("speed","kinematics","v=d/t","d:distance,t:time","m/s","Average scalar rate of distance");
Q("average_speed","kinematics","total_distance/total_time","distance,time","m/s","Scalar average");
Q("average_velocity","kinematics","delta_r/delta_t","displacement,time","m/s","Vector average velocity");
Q("density","properties","rho=m/V","m:mass,V:volume","kg/m^3","Mass per unit volume");
Q("pressure","fluids","P=F/A","F:normal force,A:area","Pa","Normal force per area");
Q("work","mechanics","W=F*s*cos(theta)","F,s,theta","J","Work by constant force");
Q("power","mechanics","P=W/t","W,t","W","Work rate");
Q("efficiency","energy","100*useful/input","useful,input","percent","Energy or power efficiency");
Q("momentum","mechanics","p=m*v","m,v","kg m/s","Linear momentum");
Q("impulse","mechanics","J=F*delta_t=delta_p","F,delta_t","N s","Momentum transfer");
Q("force","mechanics","F=m*a","m,a","N","Newton's second law");
Q("acceleration","kinematics","a=delta_v/delta_t","delta_v,delta_t","m/s^2","Velocity change rate");
Q("pythagorean","mathematics","c^2=a^2+b^2","a,b,c","same length unit","Right triangle relation");
Q("sine","mathematics","sin(theta)=opposite/hypotenuse","theta","dimensionless","Trigonometric ratio");
Q("cosine","mathematics","cos(theta)=adjacent/hypotenuse","theta","dimensionless","Trigonometric ratio");
Q("tangent","mathematics","tan(theta)=opposite/adjacent","theta","dimensionless","Trigonometric ratio");
Q("circle_area","geometry","A=pi*r^2","r","m^2","Area of circle");
Q("circle_circumference","geometry","C=2*pi*r","r","m","Circle perimeter");
Q("sphere_volume","geometry","V=4*pi*r^3/3","r","m^3","Sphere volume");
Q("sphere_area","geometry","A=4*pi*r^2","r","m^2","Sphere surface area");
Q("gradient","mathematics","(y2-y1)/(x2-x1)","x1,y1,x2,y2","dependent","Slope");
Q("kinematics_v","kinematics","v=u+a*t","u,a,t","m/s","Constant acceleration");
Q("kinematics_s","kinematics","s=u*t+0.5*a*t^2","u,t,a","m","Constant acceleration");
Q("kinematics_v2","kinematics","v^2=u^2+2*a*s","u,a,s","m^2/s^2","Constant acceleration");
Q("projectile_range","projectile","R=u^2*sin(2theta)/g","u,theta,g","m","Same launch and landing height; no drag");
Q("projectile_height","projectile","H=u^2*sin(theta)^2/(2g)","u,theta,g","m","Maximum height");
Q("projectile_time","projectile","T=2u*sin(theta)/g","u,theta,g","s","Same launch and landing height");
Q("newton_gravity","gravitation","F=G*m1*m2/r^2","m1,m2,r","N","Point masses or spherical bodies");
Q("friction","mechanics","f=mu*N","mu,N","N","Kinetic or limiting friction model");
Q("hooke","mechanics","F=-k*x","k,x","N","Linear elastic spring");
Q("centripetal","circular_motion","F=m*v^2/r","m,v,r","N","Centripetal force magnitude");
Q("angular_velocity","rotation","omega=delta_theta/delta_t","delta_theta,delta_t","rad/s","Angular rate");
Q("angular_acceleration","rotation","alpha=delta_omega/delta_t","delta_omega,delta_t","rad/s^2","Angular acceleration");
Q("torque","rotation","tau=r*F*sin(theta)","r,F,theta","N m","Moment of force");
Q("moment_of_inertia","rotation","I=sum(m_i*r_i^2)","m_i,r_i","kg m^2","Mass distribution property");
Q("rotational_law","rotation","tau=I*alpha","I,alpha","N m","Fixed-axis rigid body");
Q("angular_momentum","rotation","L=I*omega","I,omega","kg m^2/s","Fixed-axis rotation");
Q("rotational_energy","rotation","K=0.5*I*omega^2","I,omega","J","Rotational kinetic energy");
Q("stress","elasticity","stress=F/A","F,A","Pa","Force per cross-sectional area");
Q("strain","elasticity","strain=delta_L/L","delta_L,L","dimensionless","Relative extension");
Q("young_modulus","elasticity","Y=stress/strain","stress,strain","Pa","Linear elastic material property");
Q("bulk_modulus","elasticity","B=-delta_P/(delta_V/V)","delta_P,delta_V,V","Pa","Resistance to volume compression");
Q("escape_speed","gravitation","sqrt(2*G*M/r)","M,r","m/s","Escape from point-mass field");
Q("orbital_speed","gravitation","sqrt(G*M/r)","M,r","m/s","Circular orbit");
Q("orbital_period","gravitation","2*pi*sqrt(r^3/(G*M))","r,M","s","Circular orbit");
Q("shm","oscillations","x=A*cos(omega*t+phi)","A,omega,t,phi","m","Simple harmonic displacement");
Q("shm_acceleration","oscillations","a=-omega^2*x","omega,x","m/s^2","Restoring acceleration");
Q("spring_period","oscillations","2*pi*sqrt(m/k)","m,k","s","Ideal mass-spring oscillator");
Q("pendulum_period","oscillations","2*pi*sqrt(L/g)","L,g","s","Small-angle simple pendulum");
Q("fluid_pressure","fluids","P=rho*g*h","rho,g,h","Pa","Gauge pressure at depth");
Q("pascal","fluids","F1/A1=F2/A2","F1,A1,A2","N","Ideal hydraulic system");
Q("buoyancy","fluids","Fb=rho*g*V_displaced","rho,g,V","N","Archimedes principle");
Q("continuity","fluids","A1*v1=A2*v2","A1,v1,A2","m^3/s","Steady incompressible flow");
Q("bernoulli","fluids","P+0.5*rho*v^2+rho*g*h=constant","P,rho,v,g,h","Pa","Steady inviscid flow along streamline");
Q("reynolds","fluids","Re=rho*v*D/mu","rho,v,D,mu","dimensionless","Flow regime indicator");
Q("poiseuille","fluids","Q=pi*r^4*delta_P/(8*mu*L)","r,delta_P,mu,L","m^3/s","Laminar flow in circular tube");
Q("stokes_drag","fluids","F=6*pi*mu*r*v","mu,r,v","N","Low-Reynolds-number sphere drag");
Q("surface_tension","fluids","gamma=F/L","F,L","N/m","Force per length");
Q("liquid_drop_pressure","fluids","delta_P=2*gamma/r","gamma,r","Pa","Single liquid interface");
Q("soap_bubble_pressure","fluids","delta_P=4*gamma/r","gamma,r","Pa","Two interfaces");
Q("linear_expansion","thermal","delta_L=alpha*L0*delta_T","alpha,L0,delta_T","m","Small temperature change");
Q("area_expansion","thermal","delta_A=beta*A0*delta_T","beta,A0,delta_T","m^2","Small temperature change");
Q("volume_expansion","thermal","delta_V=gamma*V0*delta_T","gamma,V0,delta_T","m^3","Small temperature change");
Q("specific_heat","thermal","Q=m*c*delta_T","m,c,delta_T","J","Sensible heat");
Q("latent_heat","thermal","Q=m*L","m,L","J","Phase change");
Q("conduction","thermal","Q/t=k*A*delta_T/L","k,A,delta_T,L","W","Steady one-dimensional conduction");
Q("ideal_gas","thermodynamics","P*V=n*R*T","P,V,n,T","J","Ideal gas equation of state");
Q("molecular_gas","thermodynamics","P*V=N*k_B*T","P,V,N,T","J","Molecular ideal gas");
Q("rms_speed","kinetic_theory","sqrt(3*R*T/M)","R,T,M","m/s","Ideal gas molecules");
Q("first_law","thermodynamics","delta_U=Q-W","Q,W","J","W is work done by system");
Q("adiabatic","thermodynamics","P*V^gamma=constant","P,V,gamma","varies","Reversible ideal-gas adiabatic process");
Q("carnot","thermodynamics","eta=1-Tcold/Thot","Tcold,Thot","dimensionless","Reversible heat engine");
Q("entropy","thermodynamics","delta_S=integral(delta_Q_rev/T)","heat,T","J/K","Reversible heat transfer");
Q("boltzmann_entropy","statistical_mechanics","S=k_B*ln(Omega)","Omega","J/K","Microstate multiplicity");
Q("wave_speed","waves","v=f*lambda","f,lambda","m/s","Periodic wave");
Q("wave_number","waves","k=2*pi/lambda","lambda","rad/m","Spatial angular frequency");
Q("sound_level","acoustics","beta=10*log10(I/I0)","I,I0","dB","Sound intensity level");
Q("doppler","acoustics","f'=f*(c+vo)/(c-vs)","f,c,vo,vs","Hz","Observer/source sign convention must be selected");
Q("beat_frequency","acoustics","abs(f1-f2)","f1,f2","Hz","Two nearby frequencies");
Q("string_harmonic","waves","f_n=n*v/(2L)","n,v,L","Hz","String fixed at both ends");
Q("closed_pipe_harmonic","acoustics","f_n=(2n-1)*v/(4L)","n,v,L","Hz","Pipe closed at one end");
Q("refractive_index","optics","n=c/v","c,v","dimensionless","Phase refractive index");
Q("snell","optics","n1*sin(theta1)=n2*sin(theta2)","n1,theta1,n2","dimensionless","Angles measured from normal");
Q("critical_angle","optics","sin(C)=n2/n1","n1,n2","rad","n1 greater than n2");
Q("lens_maker","optics","1/f=(n-1)*(1/R1-1/R2)","n,R1,R2","1/m","Thin lens in air");
Q("young_slit","optics","delta_y=lambda*D/d","lambda,D,d","m","Small-angle double slit");
Q("diffraction_grating","optics","d*sin(theta)=m*lambda","d,theta,m","m","Principal maxima");
Q("rayleigh","optics","theta_min=1.22*lambda/D","lambda,D","rad","Circular aperture");
Q("malus","optics","I=I0*cos(theta)^2","I0,theta","W/m^2","Ideal linear polarizers");
Q("coulomb","electrostatics","F=k*abs(q1*q2)/r^2","q1,q2,r","N","Point charges");
Q("electric_field","electrostatics","E=F/q","F,q","N/C","Force per positive test charge");
Q("point_field","electrostatics","E=k*abs(Q)/r^2","Q,r","N/C","Point charge field magnitude");
Q("electric_potential","electrostatics","V=U/q","U,q","V","Potential energy per charge");
Q("point_potential","electrostatics","V=k*Q/r","Q,r","V","Point charge potential");
Q("electric_flux","electrostatics","Phi=E*A*cos(theta)","E,A,theta","N m^2/C","Uniform field flat surface");
Q("ohm","circuits","V=I*R","I,R","V","Ohmic conductor");
Q("resistance","circuits","R=rho*L/A","rho,L,A","ohm","Uniform conductor");
Q("electric_power","circuits","P=V*I","V,I","W","Electrical power");
Q("capacitor","circuits","C=Q/V","Q,V","F","Capacitance");
Q("parallel_plate_capacitor","circuits","C=epsilon0*A/d","A,d","F","Vacuum parallel plates");
Q("capacitor_energy","circuits","U=0.5*C*V^2","C,V","J","Stored electric energy");
Q("rc_time","circuits","tau=R*C","R,C","s","RC time constant");
Q("magnetic_charge_force","magnetism","F=q*v*B*sin(theta)","q,v,B,theta","N","Magnetic part of Lorentz force");
Q("magnetic_wire_force","magnetism","F=B*I*L*sin(theta)","B,I,L,theta","N","Straight current-carrying wire");
Q("wire_field","magnetism","B=mu0*I/(2*pi*r)","I,r","T","Long straight wire");
Q("solenoid_field","magnetism","B=mu0*n*I","n,I","T","Long ideal solenoid");
Q("magnetic_flux","magnetism","Phi=B*A*cos(theta)","B,A,theta","Wb","Uniform field");
Q("motional_emf","induction","emf=B*L*v","B,L,v","V","Perpendicular motion and field");
Q("inductor_energy","induction","U=0.5*L*I^2","L,I","J","Stored magnetic energy");
Q("rl_time","induction","tau=L/R","L,R","s","RL time constant");
Q("transformer","induction","Vs/Vp=Ns/Np","Vs,Vp,Ns,Np","dimensionless","Ideal transformer");
Q("ac_rms","ac","Vrms=Vmax/sqrt(2)","Vmax","V","Sinusoidal AC");
Q("inductive_reactance","ac","XL=omega*L","omega,L","ohm","Inductor reactance");
Q("capacitive_reactance","ac","XC=1/(omega*C)","omega,C","ohm","Capacitor reactance");
Q("resonance","ac","f0=1/(2*pi*sqrt(L*C))","L,C","Hz","Ideal LC resonance");
Q("em_wave_speed","electromagnetism","c=1/sqrt(mu0*epsilon0)","mu0,epsilon0","m/s","Vacuum electromagnetic wave");
Q("radiation_pressure_absorb","electromagnetism","p=I/c","I","Pa","Perfect absorption");
Q("radiation_pressure_reflect","electromagnetism","p=2I/c","I","Pa","Perfect reflection");
Q("lorentz_factor","relativity","gamma=1/sqrt(1-v^2/c^2)","v,c","dimensionless","Special relativity");
Q("time_dilation","relativity","dt=gamma*dt0","dt0,v","s","Proper time interval");
Q("length_contraction","relativity","L=L0/gamma","L0,v","m","Length parallel to motion");
Q("relativistic_momentum","relativity","p=gamma*m*v","m,v","kg m/s","Special relativity");
Q("mass_energy","relativity","E=m*c^2","m","J","Rest energy");
Q("photon_energy","quantum","E=h*f","h,f","J","Photon energy");
Q("photon_momentum","quantum","p=h/lambda","h,lambda","kg m/s","Photon momentum");
Q("de_broglie","quantum","lambda=h/p","h,p","m","Matter wavelength");
Q("compton_shift","quantum","delta_lambda=h/(m_e*c)*(1-cos(theta))","theta","m","Compton scattering");
Q("uncertainty","quantum","delta_x*delta_p>=hbar/2","delta_x,delta_p","J s","Heisenberg uncertainty");
Q("quantum_oscillator","quantum","E_n=(n+1/2)*hbar*omega","n,omega","J","Quantum harmonic oscillator");
Q("tunneling_approx","quantum","T=exp(-2*kappa*a)","kappa,a","dimensionless","High and wide rectangular barrier approximation");
Q("bohr_radius","atomic","a0=5.29177210903e-11","constant","m","Hydrogen Bohr radius");
Q("bohr_orbit","atomic","r_n=n^2*a0/Z","n,Z","m","Hydrogen-like Bohr model");
Q("bohr_energy","atomic","E_n=-13.6*Z^2/n^2","Z,n","eV","Hydrogen-like atom");
Q("rydberg","atomic","1/lambda=R*Z^2*(1/n1^2-1/n2^2)","R,Z,n1,n2","1/m","Hydrogen-like spectral transition");
Q("radioactive_decay","nuclear","N=N0*exp(-lambda*t)","N0,lambda,t","count","Exponential decay");
Q("activity","nuclear","A=lambda*N","lambda,N","Bq","Decay activity");
Q("half_life","nuclear","T_half=ln(2)/lambda","lambda","s","Radioactive half-life");
Q("mean_lifetime","nuclear","tau=1/lambda","lambda","s","Mean lifetime");
Q("nuclear_q","nuclear","Q=(m_initial-m_final)*c^2","m_initial,m_final","J","Reaction energy");
Q("stefan_boltzmann","thermal_radiation","P=epsilon*sigma*A*T^4","epsilon,A,T","W","Thermal radiation");
Q("wien","thermal_radiation","lambda_max*T=b","b,T","m K","Blackbody peak wavelength");
Q("hubble","cosmology","v=H0*d","H0,d","m/s","Low-redshift Hubble law");
Q("schwarzschild","relativity","rs=2*G*M/c^2","M","m","Schwarzschild radius");
Q("hall_coefficient","solid_state","RH=1/(n*q)","n,q","m^3/C","Single-carrier model");
Q("drift_velocity","solid_state","vd=I/(n*q*A)","I,n,q,A","m/s","Drude carrier drift speed");
Q("diode","semiconductor","I=Is*(exp(q*V/(n*kB*T))-1)","Is,V,n,T","A","Ideal Shockley diode equation");
Q("mosfet_saturation","semiconductor","Id=0.5*mu*Cox*(W/L)*(Vgs-Vt)^2","mu,Cox,W,L,Vgs,Vt","A","Ideal long-channel saturation model");
Q("forward_difference","numerical","f'(x)=(f(x+h)-f(x))/h","f(x),f(x+h),h","function unit/x","First-order finite difference");
Q("central_difference","numerical","f'(x)=(f(x+h)-f(x-h))/(2h)","f(x+h),f(x-h),h","function unit/x","Second-order central difference");
Q("second_difference","numerical","f''(x)=(f(x+h)-2f(x)+f(x-h))/h^2","f(x+h),f(x),f(x-h),h","function unit/x^2","Second derivative approximation");
Q("euler","numerical","y_next=y+h*f(x,y)","y,h,f","dependent unit","Forward Euler ODE step");
Q("runge_kutta4","numerical","y_next=y+h*(k1+2k2+2k3+k4)/6","y,h,k1,k2,k3,k4","dependent unit","Fourth-order Runge-Kutta step");
Q("mean","statistics","mean=sum(x)/n","x[]","input unit","Arithmetic mean");
Q("sample_variance","statistics","s2=sum((x-mean)^2)/(n-1)","x[],mean,n","unit squared","Unbiased sample variance");
Q("standard_error","statistics","SE=s/sqrt(n)","s,n","input unit","Standard error of mean");
Q("maxwell_gauss_electric","electromagnetism","div(E)=rho/epsilon0","E,rho","SI differential form","Electric Gauss law");
Q("maxwell_gauss_magnetic","electromagnetism","div(B)=0","B","SI differential form","No magnetic monopoles in classical Maxwell theory");
Q("maxwell_faraday","electromagnetism","curl(E)=-partial(B)/partial(t)","E,B,t","SI differential form","Faraday induction law");
Q("maxwell_ampere","electromagnetism","curl(B)=mu0*J+mu0*epsilon0*partial(E)/partial(t)","B,J,E,t","SI differential form","Ampere-Maxwell law");
Q("lorentz_force_law","electromagnetism","F=q*(E+v cross B)","q,E,v,B","N","Electric and magnetic force on charge");
Q("poynting_vector","electromagnetism","S=(E cross B)/mu0","E,B","W/m^2","Electromagnetic energy flux vector");
Q("schrodinger_time_dependent","quantum","i*hbar*partial(Psi)/partial(t)=Hhat*Psi","Psi,t,Hamiltonian","wavefunction equation","Time-dependent Schrödinger equation; operator equation");
Q("schrodinger_time_independent","quantum","-(hbar^2/(2m))*laplacian(psi)+V*psi=E*psi","m,psi,V,E","wavefunction equation","Stationary Schrödinger equation");
Q("quantum_probability_density","quantum","P(x)=abs(psi(x))^2","psi","probability per coordinate measure","Born rule");
Q("quantum_normalization","quantum","integral(abs(psi)^2 d_tau)=1","psi","dimensionless","Normalized wavefunction");
Q("quantum_position_operator","quantum","xhat=x","x","operator","Position operator");
Q("quantum_momentum_operator","quantum","phat=-i*hbar*nabla","nabla","momentum operator","Position representation");
Q("quantum_energy_operator","quantum","Ehat=i*hbar*partial/partial(t)","t","energy operator","Time representation");
Q("quantum_hamiltonian","quantum","Hhat=phat^2/(2m)+V","p,m,V","energy operator","Nonrelativistic Hamiltonian");
Q("quantum_expectation","quantum","<A>=integral(psi_star*Ahat*psi d_tau)","psi,Ahat","observable unit","Expectation value");
Q("quantum_commutator","quantum","[A,B]=A*B-B*A","A,B","operator","Operator commutator");
Q("dirac_equation","particle_physics","(i*hbar*gamma^mu*partial_mu-m*c)*psi=0","gamma,psi,m","spinor field equation","Relativistic spin-1/2 equation");
Q("einstein_field_equation","general_relativity","G_munu+Lambda*g_munu=(8*pi*G/c^4)*T_munu","Gmunu,Lambda,gmunu,Tmunu","tensor equation","Einstein field equations");
Q("schwarzschild_metric","general_relativity","ds^2=-(1-rs/r)c^2dt^2+(1-rs/r)^-1dr^2+r^2*dOmega^2","r,rs,t,angles","metric interval","Static spherical vacuum spacetime");
Q("maxwell_boltzmann_distribution","statistical_mechanics","f(v)=4*pi*(m/(2*pi*kB*T))^(3/2)*v^2*exp(-m*v^2/(2*kB*T))","m,kB,T,v","probability density","Speed distribution of ideal classical gas");
Q("partition_function","statistical_mechanics","Z=sum_i(exp(-E_i/(kB*T)))","Ei,kB,T","dimensionless","Canonical partition function");
Q("boltzmann_probability","statistical_mechanics","P_i=exp(-E_i/(kB*T))/Z","Ei,kB,T,Z","dimensionless","Canonical state probability");
Q("helmholtz_free_energy","thermodynamics","F=U-T*S","U,T,S","J","Helmholtz free energy");
Q("gibbs_free_energy","thermodynamics","G=H-T*S","H,T,S","J","Gibbs free energy");
Q("equipartition","statistical_mechanics","mean(E)=kB*T/2","kB,T","J per quadratic degree","Equipartition theorem");
Q("planck_spectral_radiance","thermal_radiation","B_lambda=2*h*c^2/lambda^5/(exp(h*c/(lambda*kB*T))-1)","h,c,lambda,kB,T","W sr^-1 m^-3","Planck blackbody spectrum");
Q("newton_cooling","thermal","dT/dt=-k*(T-T_environment)","k,T,T_environment","K/s","Lumped-body cooling model");
Q("heat_equation","mathematical_physics","partial(T)/partial(t)=alpha*laplacian(T)","T,t,alpha","PDE","Diffusion of heat");
Q("wave_equation","mathematical_physics","partial2(y)/partial(t)2=v^2*partial2(y)/partial(x)2","y,t,x,v","PDE","Classical wave equation");
Q("laplace_equation","mathematical_physics","laplacian(phi)=0","phi","PDE","Source-free scalar potential");
Q("poisson_equation","mathematical_physics","laplacian(phi)=-rho/epsilon0","phi,rho","PDE","Electrostatic potential equation");
Q("first_order_ode","mathematical_physics","dy/dx+P*y=Q","y,P,Q","ODE","First-order linear differential equation");
Q("exponential_growth","mathematical_physics","dy/dt=k*y","y,k","ODE","Exponential growth");
Q("exponential_decay","mathematical_physics","dy/dt=-k*y","y,k","ODE","Exponential decay");
Q("harmonic_oscillator_ode","mathematical_physics","m*d2x/dt2+k*x=0","m,k,x","ODE","Undamped harmonic oscillator");
Q("trapezoidal_rule","numerical","I=h/2*(f0+2*sum(interior)+fn)","h,samples","function unit*x unit","Composite trapezoidal integration");
Q("simpson_rule","numerical","I=h/3*(f0+4*f1+2*f2+...+fn)","h,samples","function unit*x unit","Composite Simpson integration; even number of subintervals");
Q("linear_regression","experimental","y=m*x+c","m,c,x","dependent unit","Straight-line calibration model");
Q("correlation_coefficient","experimental","r=cov(x,y)/(sigma_x*sigma_y)","cov,sigma_x,sigma_y","dimensionless","Pearson correlation coefficient");
Q("kepler_third_law","astronomy","T^2=4*pi^2*r^3/(G*M)","T,r,M","s^2","Circular orbit around dominant mass");
Q("hubble_law","cosmology","v=H0*d","H0,d","m/s","Low-redshift expansion relation");
Q("fermi_dirac_distribution","solid_state","f(E)=1/(exp((E-mu)/(kB*T))+1)","E,mu,kB,T","dimensionless","Fermion occupation probability");
Q("bragg_law","solid_state","2*d*sin(theta)=n*lambda","d,theta,n,lambda","m","Crystal diffraction condition");
Q("hall_voltage","solid_state","VH=I*B/(n*q*t)","I,B,n,q,t","V","Single-carrier Hall geometry");
Q("semiconductor_conductivity","solid_state","sigma=q*(n*mu_n+p*mu_p)","q,n,mu_n,p,mu_p","S/m","Electron and hole conductivity");
Q("mosfet_square_law","semiconductor","ID=0.5*mu*Cox*(W/L)*(VGS-VT)^2","mu,Cox,W,L,VGS,VT","A","Ideal long-channel saturation approximation");
Q("nuclear_conservation","nuclear","sum(A_initial)=sum(A_final); sum(Z_initial)=sum(Z_final)","mass_number,atomic_number","conserved integers","Nuclear reaction bookkeeping");
Q("charge_conservation","particle_physics","sum(q_initial)=sum(q_final)","charges","C","Electric charge conservation");
Q("baryon_conservation","particle_physics","B_initial=B_final","baryon_numbers","integer","Baryon number conservation");
Q("lepton_conservation","particle_physics","L_initial=L_final","lepton_numbers","integer","Lepton number conservation");
Q("kepler_law","gravitation","T^2 proportional to r^3","T,r","s^2/m^3","Kepler third law for fixed central mass");
Q("radiation_pressure_reflection","electromagnetism","p=2*I/c","I","Pa","Perfect reflection");
Q("radiation_pressure_absorption","electromagnetism","p=I/c","I","Pa","Perfect absorption");
Q("weight","mechanics","W=m*g","m,g","N","Gravitational force near a planetary surface");
Q("normal_force_horizontal","mechanics","N=m*g","m,g","N","Horizontal surface with no other vertical forces");
Q("tension_hanging_mass","mechanics","T=m*g","m,g","N","Stationary ideal hanging mass");
Q("friction_force","mechanics","f=mu*N","mu,N","N","Friction magnitude");
Q("gravitational_field_strength","gravitation","g=G*M/r^2","G,M,r","m/s^2","Point-mass gravitational field");
Q("gravitational_potential","gravitation","V=-G*M/r","G,M,r","J/kg","Potential relative to infinity");
Q("gravitational_potential_energy","gravitation","U=-G*M*m/r","G,M,m,r","J","Two-body potential energy");
Q("centripetal_acceleration","circular_motion","a=v^2/r","v,r","m/s^2","Radial acceleration");
Q("centripetal_force","circular_motion","F=m*v^2/r","m,v,r","N","Radial force magnitude");
Q("angular_frequency","oscillations","omega=2*pi*f","f","rad/s","Angular frequency");
Q("elastic_potential_energy","mechanics","U=0.5*k*x^2","k,x","J","Ideal spring potential energy");
Q("apparent_weight","fluids","W_app=m*g-F_b","m,g,Fb","N","Weight measured in fluid");
Q("thermal_celsius_kelvin","thermal","T_K=T_C+273.15","T_C","K","Temperature conversion");
Q("thermal_fahrenheit","thermal","T_F=9*T_C/5+32","T_C","degF","Temperature conversion");
Q("gas_boyle","gas_laws","P1*V1=P2*V2","P1,V1,P2","Pa m^3","Constant temperature and amount");
Q("gas_charles","gas_laws","V1/T1=V2/T2","V1,T1,T2","m^3/K","Constant pressure and amount");
Q("gas_pressure_law","gas_laws","P1/T1=P2/T2","P1,T1,T2","Pa/K","Constant volume and amount");
Q("combined_gas_law","gas_laws","P1*V1/T1=P2*V2/T2","P1,V1,T1,P2","Pa m^3/K","Fixed amount of ideal gas");
Q("heat_capacity_constant_volume","thermodynamics","Cv=(partial U/partial T)_V","U,T,V","J/K","Constant-volume heat capacity");
Q("heat_capacity_constant_pressure","thermodynamics","Cp=(partial H/partial T)_P","H,T,P","J/K","Constant-pressure heat capacity");
Q("mayer_relation","thermodynamics","Cp-Cv=R","Cp,Cv,R","J/(mol K)","Molar ideal-gas heat capacities");
Q("heat_engine_efficiency","thermodynamics","eta=W/QH","W,QH","dimensionless","Heat engine efficiency");
Q("capacitor_series","circuits","1/Ceq=sum(1/Ci)","Ci[]","F","Capacitors in series");
Q("capacitor_parallel","circuits","Ceq=sum(Ci)","Ci[]","F","Capacitors in parallel");
Q("resistor_series","circuits","Req=sum(Ri)","Ri[]","ohm","Resistors in series");
Q("resistor_parallel","circuits","1/Req=sum(1/Ri)","Ri[]","ohm","Resistors in parallel");
Q("kirchhoff_current","circuits","sum(I_in)=sum(I_out)","currents","A","Charge conservation at a node");
Q("kirchhoff_voltage","circuits","sum(V_loop)=0","voltages","V","Energy conservation around a loop");
Q("capacitor_charging","circuits","Q=CV*(1-exp(-t/(R*C)))","C,V,R,t","C","RC charging from zero charge");
Q("capacitor_discharging","circuits","Q=Q0*exp(-t/(R*C))","Q0,R,C,t","C","RC discharge");
Q("faraday_law","induction","emf=-N*d(Phi_B)/dt","N,dPhi,dt","V","Electromagnetic induction");
Q("lenz_law","induction","induced_current_opposes_flux_change","flux change","direction rule","Lenz law");
Q("self_inductance","induction","emf=-L*dI/dt","L,dI,dt","V","Inductor voltage");
Q("rl_time_constant","induction","tau=L/R","L,R","s","RL transient");
Q("transformer_power","induction","Vp*Ip=Vs*Is","Vp,Ip,Vs","W","Ideal transformer power conservation");
Q("ac_impedance","ac","Z=sqrt(R^2+(XL-XC)^2)","R,XL,XC","ohm","Series RLC impedance magnitude");
Q("ac_average_power","ac","P=Vrms*Irms*cos(phi)","Vrms,Irms,phi","W","Real AC power");
Q("electromagnetic_energy_density","electromagnetism","u=0.5*epsilon0*E^2+B^2/(2*mu0)","E,B","J/m^3","Electric plus magnetic field energy");
Q("special_relativistic_energy","relativity","E=sqrt(p^2*c^2+m^2*c^4)","p,m","J","Total relativistic energy");
Q("relativistic_kinetic_energy","relativity","K=(gamma-1)*m*c^2","gamma,m","J","Relativistic kinetic energy");
Q("photoelectric_equation","modern_physics","Kmax=h*f-phi","h,f,phi","J","Einstein photoelectric equation");
Q("photon_wavelength","quantum","lambda=c/f","c,f","m","Photon wavelength");
Q("reduced_planck_constant","quantum","hbar=h/(2*pi)","h","J s","Reduced Planck constant");
Q("compton_scattering","quantum","delta_lambda=h/(m_e*c)*(1-cos(theta))","h,m_e,c,theta","m","Compton wavelength shift");
Q("quantum_uncertainty_energy_time","quantum","delta_E*delta_t>=hbar/2","delta_E,delta_t","J s","Energy-time uncertainty relation");
Q("quantum_tunneling_decay","quantum","T approximately exp(-2*kappa*a)","kappa,a","dimensionless","Rectangular barrier approximation");
Q("nuclear_binding_energy","nuclear","BE=delta_m*c^2","delta_m","J","Mass defect binding energy");
Q("nuclear_reaction_q_value","nuclear","Q=(m_initial-m_final)*c^2","m_initial,m_final","J","Reaction Q value");
Q("nuclear_half_life","nuclear","T_half=ln(2)/lambda","lambda","s","Radioactive half-life");
Q("nuclear_mean_lifetime","nuclear","tau=1/lambda","lambda","s","Mean lifetime");
Q("luminosity","astrophysics","L=4*pi*R^2*sigma*T^4","R,T","W","Blackbody stellar luminosity");
Q("inverse_square_law","astrophysics","F=L/(4*pi*d^2)","L,d","W/m^2","Flux at distance d");
Q("redshift","astrophysics","z=(lambda_obs-lambda_emit)/lambda_emit","lambda_obs,lambda_emit","dimensionless","Spectral redshift");
Q("critical_density","cosmology","rho_c=3*H^2/(8*pi*G)","H,G","kg/m^3","Critical density in cosmology");
Q("solid_state_ohm","solid_state","J=sigma*E","sigma,E","A/m^2","Microscopic Ohm law");
Q("conductivity_resistivity","solid_state","sigma=1/rho","rho","S/m","Reciprocal material property");
Q("debye_temperature","solid_state","Theta_D=hbar*omega_D/kB","omega_D","K","Debye temperature");
Q("diode_shockley","semiconductor","I=Is*(exp(q*V/(n*kB*T))-1)","Is,q,V,n,kB,T","A","Ideal diode model");
Q("bjt_current","semiconductor","IE=IC+IB","IC,IB","A","BJT current conservation");
Q("calculus_power_rule","mathematics","d(x^n)/dx=n*x^(n-1)","n,x","varies","Power differentiation rule");
Q("calculus_exponential","mathematics","d(exp(x))/dx=exp(x)","x","varies","Exponential derivative");
Q("calculus_sine","mathematics","d(sin(x))/dx=cos(x)","x","varies","Sine derivative");
Q("calculus_power_integral","mathematics","integral(x^n dx)=x^(n+1)/(n+1)+C","n,x","varies","For n not equal to -1");
Q("vector_gradient","vector_calculus","grad(f)=nabla(f)","f","field per length","Scalar field gradient");
Q("vector_divergence","vector_calculus","div(A)=nabla dot A","A","field per length","Vector field divergence");
Q("vector_curl","vector_calculus","curl(A)=nabla cross A","A","field per length","Vector field curl");
Q("vector_laplacian","vector_calculus","laplacian(f)=nabla^2(f)","f","field per length squared","Scalar Laplacian");
Q("trapezoidal_integration","numerical","I=h/2*(f0+2*sum(fi)+fn)","h,samples","integral unit","Composite trapezoidal rule");
Q("simpson_integration","numerical","I=h/3*(f0+4*f1+2*f2+...+fn)","h,samples","integral unit","Composite Simpson rule");
Q("euler_ode","numerical","y[n+1]=y[n]+h*f(x[n],y[n])","x,y,h,f","dependent variable","Forward Euler method");
Q("runge_kutta_fourth_order","numerical","y[n+1]=y[n]+h*(k1+2*k2+2*k3+k4)/6","y,h,k1,k2,k3,k4","dependent variable","Fourth-order Runge-Kutta method");
Q("absolute_measurement_error","experimental","abs(measured-true)","measured,true","measurement unit","Absolute error");
Q("relative_measurement_error","experimental","abs(measured-true)/abs(true)","measured,true","dimensionless","Relative error");
Q("percentage_uncertainty","experimental","100*delta_x/x","delta_x,x","percent","Relative uncertainty as percentage");
Q("sample_standard_deviation","experimental","sqrt(sum((x-mean)^2)/(n-1))","x[],n","measurement unit","Sample standard deviation");
Q("standard_error_mean","experimental","s/sqrt(n)","s,n","measurement unit","Standard error");
Q("position_vector","vector_kinematics","r(t)=x(t)i+y(t)j+z(t)k","x,y,z,t","m","Position vector in Cartesian coordinates");
Q("velocity_vector","vector_kinematics","v=dr/dt","r,t","m/s","First time derivative of position");
Q("acceleration_vector","vector_kinematics","a=dv/dt=d2r/dt2","v,r,t","m/s^2","Second time derivative of position");
Q("projectile_horizontal_component","projectile","ux=u*cos(theta)","u,theta","m/s","Horizontal launch velocity");
Q("projectile_vertical_component","projectile","uy=u*sin(theta)","u,theta","m/s","Vertical launch velocity");
Q("projectile_horizontal_position","projectile","x=u*cos(theta)*t","u,theta,t","m","No horizontal acceleration");
Q("projectile_vertical_position","projectile","y=u*sin(theta)*t-0.5*g*t^2","u,theta,t,g","m","Vertical projectile displacement");
Q("average_velocity_constant_acceleration","kinematics","v_avg=(u+v)/2","u,v","m/s","Constant acceleration");
Q("coefficient_restitution","collisions","e=(v2-v1)/(u1-u2)","u1,u2,v1,v2","dimensionless","One-dimensional collision convention");
Q("rolling_no_slip","rotation","v=r*omega","r,omega","m/s","Pure rolling constraint");
Q("shear_viscosity","fluids","eta=shear_stress/(du/dy)","shear_stress,velocity_gradient","Pa s","Newtonian fluid viscosity");
Q("spherical_wave_intensity","waves","I=P/(4*pi*r^2)","P,r","W/m^2","Isotropic point source");
Q("law_reflection","optics","i=r","i,r","rad","Angles measured from normal");
Q("mirror_equation","optics","1/f=1/u+1/v","f,u,v","1/m","Spherical mirror paraxial approximation");
Q("thin_lens_equation","optics","1/f=1/do+1/di","f,do,di","1/m","Thin lens sign convention");
Q("magnification_height","optics","m=hi/ho","hi,ho","dimensionless","Transverse magnification");
Q("magnification_distance","optics","m=-di/do","di,do","dimensionless","Common real-is-positive thin lens convention");
Q("lens_power","optics","P=1/f","f","diopter","Focal length in metres");
Q("young_double_slit","optics","delta_y=lambda*D/d","lambda,D,d","m","Small-angle fringe spacing");
Q("single_slit_diffraction","optics","a*sin(theta)=m*lambda","a,theta,m,lambda","m","Dark fringes");
Q("gauss_integral_law","electrostatics","integral(E dot dA)=Q_enclosed/epsilon0","E,A,Q_enclosed","N m^2/C","Integral Gauss law");
Q("potential_energy_charges","electrostatics","U=k*q1*q2/r","q1,q2,r","J","Two point charges");
Q("capacitor_energy_charge","circuits","U=Q^2/(2*C)","Q,C","J","Stored capacitor energy");
Q("magnetic_lorentz_vector","magnetism","F=q*(E+v cross B)","q,E,v,B","N","Full Lorentz force");
Q("faraday_induction","induction","emf=-N*d(Phi_B)/dt","N,dPhi_B,dt","V","Faraday law with Lenz sign");
Q("self_induction","induction","emf=-L*dI/dt","L,dI,dt","V","Self-induced EMF");
Q("rms_current","ac","Irms=Imax/sqrt(2)","Imax","A","Sinusoidal current");
Q("capacitive_reactance","ac","XC=1/(omega*C)","omega,C","ohm","Capacitive reactance");
Q("inductive_reactance","ac","XL=omega*L","omega,L","ohm","Inductive reactance");
Q("electromagnetic_wave_relation","electromagnetism","c=f*lambda","f,lambda","m/s","Vacuum wave relation");
Q("electric_magnetic_field_amplitude","electromagnetism","E=c*B","E,B","V/m and T","Plane electromagnetic wave in vacuum");
Q("radiation_pressure_absorbed","electromagnetism","p=I/c","I","Pa","Absorbing surface");
Q("radiation_pressure_reflected","electromagnetism","p=2*I/c","I","Pa","Perfectly reflecting surface");
Q("photon_wavelength_from_momentum","quantum","lambda=h/p","h,p","m","Photon or de Broglie relation");
Q("atomic_transition_energy","atomic","delta_E=h*f","delta_E,f","J","Photon energy transition");
Q("nuclear_mass_defect","nuclear","BE=delta_m*c^2","delta_m","J","Binding energy from mass defect");
Q("nuclear_mass_number_conservation","nuclear","sum(A_initial)=sum(A_final)","A_initial,A_final","integer","Nucleon number conservation");
Q("nuclear_atomic_number_conservation","nuclear","sum(Z_initial)=sum(Z_final)","Z_initial,Z_final","integer","Charge conservation in nuclear reactions");
Q("planck_radiation","thermal_radiation","B_lambda=2*h*c^2/lambda^5/(exp(h*c/(lambda*kB*T))-1)","h,c,lambda,kB,T","spectral radiance","Planck blackbody radiation");
Q("newton_law_cooling","thermal","dT/dt=-k*(T-Tenv)","k,T,Tenv","K/s","Newton cooling approximation");
Q("linear_regression","experimental","y=m*x+c","m,c,x","dependent unit","Linear fit model");
Q("variance_sample","experimental","s2=sum((xi-xbar)^2)/(n-1)","xi,xbar,n","unit squared","Sample variance");
#undef Q
    return x;
}

/* Basic mechanics */
F1(velocity,2,v[1]!=0?v[0]/v[1]:NAN)
F1(acceleration,3,v[2]!=0?(v[1]-v[0])/v[2]:NAN)
F1(displacement,3,v[0]*v[1]+0.5*v[2]*v[1]*v[1])
F1(force,2,v[0]*v[1])
F1(momentum,2,v[0]*v[1])
F1(impulse,2,v[0]*v[1])
F1(kinetic,2,v[0]>=0?0.5*v[0]*v[1]*v[1]:NAN)
F1(potential,3,v[0]*v[1]*v[2])
F1(work,3,v[0]*v[1]*cos(v[2]*PI/180.0))
F1(power,2,v[1]!=0?v[0]/v[1]:NAN)
F1(pressure,2,v[1]>0?v[0]/v[1]:NAN)
F1(density,2,v[1]>0?v[0]/v[1]:NAN)
F1(hydro,3,v[0]>=0&&v[1]>=0&&v[2]>=0?v[0]*v[1]*v[2]:NAN)
F1(buoyancy,3,v[0]>=0&&v[1]>=0&&v[2]>=0?v[0]*v[1]*v[2]:NAN)
F1(centripetal,2,v[1]>0?v[0]*v[0]/v[1]:NAN)
F1(spring,2,-v[0]*v[1])
F1(spring_energy,2,0.5*v[0]*v[1]*v[1])
F1(heat,3,v[0]*v[1]*v[2])
F1(latent,2,v[0]*v[1])
F1(efficiency,2,v[1]>0?100*v[0]/v[1]:NAN)
F1(wave,2,v[0]*v[1])
F1(thermal,3,v[0]*(1+v[1]*v[2]))
F1(carnot,2,v[1]>0&&v[0]>=0&&v[0]<=v[1]?100*(1-v[0]/v[1]):NAN)
F1(finalv,3,v[0]*v[0]+2*v[1]*v[2]>=0?sqrt(v[0]*v[0]+2*v[1]*v[2]):NAN)
F1(frequency,1,v[0]>0?1/v[0]:NAN)
F1(pendulum,2,v[0]>0&&v[1]>0?2*PI*sqrt(v[0]/v[1]):NAN)
F1(gravitation,3,v[0]>=0&&v[1]>=0&&v[2]>0?G_CONST*v[0]*v[1]/(v[2]*v[2]):NAN)
F1(orbital,2,v[0]>=0&&v[1]>0?sqrt(G_CONST*v[0]/v[1]):NAN)
F1(escape,2,v[0]>=0&&v[1]>0?sqrt(2*G_CONST*v[0]/v[1]):NAN)
F1(idealgas,3,v[0]>=0&&v[1]>0&&v[2]>=0?v[0]*R_GAS*v[2]/v[1]:NAN)
F1(doppler,4,v[0]>0&&v[3]>0&&fabs(v[1])<v[3]&&fabs(v[2])<v[3]?v[0]*(v[3]+v[2])/(v[3]-v[1]):NAN)
F1(reynolds,3,v[0]>=0&&v[1]>=0&&v[2]>0?v[0]*v[1]/v[2]:NAN)
F1(projectile_range,3,v[2]>0?v[0]*v[0]*sin(2*v[1]*PI/180.0)/v[2]:NAN)
F1(projectile_height,3,v[2]>0?v[0]*v[0]*pow(sin(v[1]*PI/180.0),2)/(2*v[2]):NAN)
F1(projectile_time,3,v[2]>0?2*v[0]*sin(v[1]*PI/180.0)/v[2]:NAN)
F1(angular_velocity,2,v[1]!=0?v[0]/v[1]:NAN)
F1(angular_acceleration,2,v[1]!=0?v[0]/v[1]:NAN)
F1(torque,3,v[0]*v[1]*sin(v[2]*PI/180.0))
F1(rotational_energy,2,0.5*v[0]*v[1]*v[1])
F1(angular_momentum,2,v[0]*v[1])
F1(stress,2,v[1]>0?v[0]/v[1]:NAN)
F1(strain,2,v[1]!=0?v[0]/v[1]:NAN)
F1(young_modulus,2,v[1]!=0?v[0]/v[1]:NAN)
F1(bulk_modulus,3,v[2]!=0?-v[0]/(v[1]/v[2]):NAN)
F1(orbital_period,2,v[0]>0&&v[1]>0?2*PI*sqrt(v[0]*v[0]*v[0]/(G_CONST*v[1])):NAN)
F1(spring_period,2,v[0]>0&&v[1]>0?2*PI*sqrt(v[0]/v[1]):NAN)
F1(shm_displacement,4,v[0]*cos(v[1]*v[2]+v[3]))
F1(shm_velocity,4,-v[0]*v[1]*sin(v[1]*v[2]+v[3]))
F1(shm_acceleration,2,-v[0]*v[0]*v[1])
F1(escape_from_g,2,v[0]>=0&&v[1]>0?sqrt(2*v[0]*v[1]):NAN)

F1(weight_force,2,v[0]*v[1])
F1(friction_force,2,v[0]*v[1])
F1(gravitational_field,2,v[1]>0?G_CONST*v[0]/(v[1]*v[1]):NAN)
F1(gravitational_potential,2,v[1]>0?-G_CONST*v[0]/v[1]:NAN)
F1(gravitational_potential_energy,3,v[2]>0?-G_CONST*v[0]*v[1]/v[2]:NAN)
F1(centripetal_exact,3,v[2]>0?v[0]*v[1]*v[1]/v[2]:NAN)
F1(celsius_to_kelvin,1,v[0]+273.15)
F1(celsius_to_fahrenheit,1,v[0]*9.0/5.0+32.0)
F1(fahrenheit_to_celsius,1,(v[0]-32.0)*5.0/9.0)
F1(electrical_energy,3,v[0]*v[1]*v[2])
F1(heat_engine_efficiency,2,v[1]>0?100*v[0]/v[1]:NAN)
F1(electric_resistivity,3,v[2]>0?v[0]*v[2]/v[1]:NAN)
F1(hall_voltage,5,v[2]!=0&&v[4]!=0?v[0]*v[1]/(v[2]*v[3]*v[4]):NAN)
F1(bragg_spacing,3,v[1]!=0?v[0]*v[2]/(2*sin(v[1]*PI/180.0)):NAN)
F1(kepler_period,2,v[0]>0&&v[1]>0?2*PI*sqrt(v[0]*v[0]*v[0]/(G_CONST*v[1])):NAN)

/* Fluids, heat and gases */
F1(pascal_force,3,v[1]>0?v[0]*v[2]/v[1]:NAN)
F1(continuity_speed,3,v[2]>0?v[0]*v[1]/v[2]:NAN)
F1(bernoulli_pressure,6,v[0]+0.5*v[1]*(v[2]*v[2]-v[3]*v[3])+v[1]*G_STANDARD*(v[4]-v[5]))
F1(torricelli,1,v[0]>=0?sqrt(2*G_STANDARD*v[0]):NAN)
F1(poisseuille,4,v[2]>0&&v[3]>0?PI*pow(v[0],4)*v[1]/(8*v[2]*v[3]):NAN)
F1(stokes,3,6*PI*v[0]*v[1]*v[2])
F1(surface_tension,2,v[1]>0?v[0]/v[1]:NAN)
F1(drop_pressure,2,v[1]>0?2*v[0]/v[1]:NAN)
F1(bubble_pressure,2,v[1]>0?4*v[0]/v[1]:NAN)
F1(area_expansion,3,v[0]*v[1]*v[2])
F1(volume_expansion,3,v[0]*v[1]*v[2])
F1(specific_heat,3,v[0]!=0&&v[1]!=0?v[2]/(v[0]*v[1]):NAN)
F1(heat_capacity,2,v[1]!=0?v[0]/v[1]:NAN)
F1(conduction,4,v[3]>0?v[0]*v[1]*v[2]/v[3]:NAN)
F1(gas_density,3,v[2]>0?v[0]*v[1]/(R_GAS*v[2]):NAN)
F1(rms_speed,2,v[1]>0&&v[0]>=0?sqrt(3*R_GAS*v[0]/v[1]):NAN)
F1(molecular_ke,1,1.5*K_BOLTZMANN*v[0])
F1(adiabatic_pressure,4,v[0]>0&&v[1]>0&&v[2]>0? v[0]*pow(v[1]/v[2],v[3]):NAN)
F1(entropy_boltzmann,1,v[0]>0?K_BOLTZMANN*log(v[0]):NAN)
F1(helmholtz,3,v[0]-v[1]*v[2])
F1(gibbs,3,v[0]-v[1]*v[2])
F1(sound_speed,3,v[0]>=0&&v[1]>=0&&v[2]>0?sqrt(v[0]*R_GAS*v[1]/v[2]):NAN)

/* Waves and optics */
F1(wave_number,1,2*PI/v[0])
F1(sound_level,2,v[0]>0&&v[1]>0?10*log10(v[0]/v[1]):NAN)
F1(beat,2,fabs(v[0]-v[1]))
F1(string_harmonic,3,v[2]>0?v[0]*v[1]/(2*v[2]):NAN)
F1(closed_pipe_harmonic,3,v[2]>0?(2*v[0]-1)*v[1]/(4*v[2]):NAN)
F1(refractive_index,2,v[1]>0?v[0]/v[1]:NAN)
F1(snell_angle,3,v[0]>0&&v[2]>0?asin(fmax(-1.0,fmin(1.0,v[0]*sin(v[1]*PI/180.0)/v[2])))*180.0/PI:NAN)
F1(critical_angle,2,v[0]>v[1]&&v[0]>0?asin(v[1]/v[0])*180.0/PI:NAN)
F1(apparent_depth,2,v[1]>0?v[0]/v[1]:NAN)
F1(optical_path,2,v[0]*v[1])
F1(lens_power,1,v[0]!=0?1/v[0]:NAN)
F1(lens_focal,3,(v[0]!=0&&v[1]!=0&&v[2]!=0)?1/((v[0]-1)*(1/v[1]-1/v[2])):NAN)
F1(magnification,2,v[1]!=0?v[0]/v[1]:NAN)
F1(young_slit,3,v[2]>0?v[0]*v[1]/v[2]:NAN)
F1(single_slit_angle,3,v[0]>0?asin(fmax(-1.0,fmin(1.0,v[1]*v[2]/v[0])))*180.0/PI:NAN)
F1(grating_angle,3,v[0]>0?asin(fmax(-1.0,fmin(1.0,v[1]*v[2]/v[0])))*180.0/PI:NAN)
F1(rayleigh,2,v[1]>0?1.22*v[0]/v[1]:NAN)
F1(malus,2,v[0]*pow(cos(v[1]*PI/180.0),2))
F1(brewster,2,atan(v[0]/v[1])*180.0/PI)

/* Electricity and circuits */
F1(charge,2,v[0]*v[1])
F1(coulomb,3,v[2]>0?(1/(4*PI*EPSILON_0))*fabs(v[0]*v[1])/(v[2]*v[2]):NAN)
F1(point_electric_field,2,v[1]>0?(1/(4*PI*EPSILON_0))*fabs(v[0])/(v[1]*v[1]):NAN)
F1(point_potential,2,v[1]!=0?(1/(4*PI*EPSILON_0))*v[0]/v[1]:NAN)
F1(electric_potential,2,v[1]!=0?v[0]/v[1]:NAN)
F1(electric_flux,3,v[0]*v[1]*cos(v[2]*PI/180.0))
F1(ohm_voltage,2,v[0]*v[1])
F1(resistance,3,v[2]>0?v[0]*v[1]/v[2]:NAN)
F1(electric_power,2,v[0]*v[1])
F1(capacitance,2,v[1]!=0?v[0]/v[1]:NAN)
F1(plate_capacitance,2,EPSILON_0*v[0]/v[1])
F1(dielectric_capacitance,3,EPSILON_0*v[0]*v[1]/v[2])
F1(capacitor_energy,2,0.5*v[0]*v[1]*v[1])
F1(rc_time,2,v[0]*v[1])
F1(rc_charge,4,v[0]>0&&v[1]>=0&&v[2]>0?v[0]*v[1]*(1-exp(-v[3]/(v[0]*v[2]))):NAN)
F1(rc_discharge,4,v[1]>0&&v[2]>0?v[0]*exp(-v[3]/(v[1]*v[2])):NAN)
F1(magnetic_charge_force,4,fabs(v[0]*v[1]*v[2]*sin(v[3]*PI/180.0)))
F1(magnetic_wire_force,4,fabs(v[0]*v[1]*v[2]*sin(v[3]*PI/180.0)))
F1(wire_field,2,MU_0*v[0]/(2*PI*v[1]))
F1(solenoid_field,2,MU_0*v[0]*v[1])
F1(magnetic_flux,3,v[0]*v[1]*cos(v[2]*PI/180.0))
F1(magnetic_dipole,3,v[0]*v[1]*v[2])
F1(coil_torque,5,v[0]*v[1]*v[2]*v[3]*sin(v[4]*PI/180.0))
F1(motional_emf,3,v[0]*v[1]*v[2])
F1(inductor_energy,2,0.5*v[0]*v[1]*v[1])
F1(rl_time,2,v[1]>0?v[0]/v[1]:NAN)
F1(transformer_voltage,3,v[2]!=0?v[0]*v[1]/v[2]:NAN)
F1(transformer_current,3,v[2]!=0?v[0]*v[1]/v[2]:NAN)
F1(ac_rms,1,v[0]/sqrt(2))
F1(inductive_reactance,2,v[0]*v[1])
F1(capacitive_reactance,2,v[0]>0&&v[1]>0?1/(v[0]*v[1]):NAN)
F1(impedance,3,sqrt(v[0]*v[0]+(v[1]-v[2])*(v[1]-v[2])))
F1(ac_power,3,v[0]*v[1]*cos(v[2]*PI/180.0))
F1(rlc_resonance,2,v[0]>0&&v[1]>0?1/(2*PI*sqrt(v[0]*v[1])):NAN)

/* Electromagnetism, modern and quantum physics */
F1(em_wave_speed,2,v[0]>0&&v[1]>0?1/sqrt(v[0]*v[1]):NAN)
F1(em_energy_density,2,0.5*EPSILON_0*v[0]*v[0]+v[1]*v[1]/(2*MU_0))
F1(radiation_pressure,2,v[1]==0?v[0]/C_LIGHT:2*v[0]/C_LIGHT)
F1(lorentz_factor,2,fabs(v[0])<v[1]&&v[1]>0?1/sqrt(1-v[0]*v[0]/(v[1]*v[1])):NAN)
F1(time_dilation,2,fabs(v[1])<C_LIGHT?v[0]/sqrt(1-v[1]*v[1]/(C_LIGHT*C_LIGHT)):NAN)
F1(length_contraction,2,fabs(v[1])<C_LIGHT?v[0]*sqrt(1-v[1]*v[1]/(C_LIGHT*C_LIGHT)):NAN)
F1(relativistic_momentum,2,fabs(v[1])<C_LIGHT?v[0]*v[1]/sqrt(1-v[1]*v[1]/(C_LIGHT*C_LIGHT)):NAN)
F1(rest_energy,1,v[0]*C_LIGHT*C_LIGHT)
F1(relativistic_energy,2,sqrt(v[0]*v[0]*C_LIGHT*C_LIGHT*C_LIGHT*C_LIGHT+v[1]*v[1]*C_LIGHT*C_LIGHT))
F1(velocity_addition,2,(1+v[0]*v[1]/(C_LIGHT*C_LIGHT))!=0?(v[0]+v[1])/(1+v[0]*v[1]/(C_LIGHT*C_LIGHT)):NAN)
F1(photon_energy,1,H_PLANCK*v[0])
F1(photon_momentum,1,H_PLANCK/v[0])
F1(de_broglie,1,H_PLANCK/v[0])
F1(photoelectric_ke,2,H_PLANCK*v[0]-v[1])
F1(stopping_voltage,1,v[0]/E_CHARGE)
F1(compton_shift,1,H_PLANCK/(M_ELECTRON*C_LIGHT)*(1-cos(v[0]*PI/180.0)))
F1(uncertainty_product,2,v[0]*v[1])
F1(quantum_oscillator,2,(v[0]+0.5)*HBAR*v[1])
F1(tunnel_kappa,3,sqrt(2*v[0]*(v[1]-v[2]))/HBAR)
F1(tunnel_probability,2,exp(-2*v[0]*v[1]))
F1(bohr_orbit,2,v[1]>0?v[0]*v[0]*5.29177210903e-11/v[1]:NAN)
F1(bohr_energy,2,-13.6*v[0]*v[0]/(v[1]*v[1]))
F1(rydberg_wavelength,3,v[0]>0&&v[2]>v[1]?1/(RYDBERG*v[0]*v[0]*(1/(v[1]*v[1])-1/(v[2]*v[2]))):NAN)
F1(decay,3,v[0]*exp(-v[1]*v[2]))
F1(activity,2,v[0]*v[1])
F1(half_life,1,v[0]>0?log(2)/v[0]:NAN)
F1(mean_lifetime,1,v[0]>0?1/v[0]:NAN)
F1(nuclear_energy,2,(v[0]-v[1])*C_LIGHT*C_LIGHT)
F1(stefan,3,v[0]*SIGMA_SB*v[1]*pow(v[2],4))
F1(net_radiation,4,v[0]*SIGMA_SB*v[1]*(pow(v[2],4)-pow(v[3],4)))
F1(wien,1,WIEN_B/v[0])
F1(hubble,2,v[0]*v[1])
F1(schwarzschild,1,2*G_CONST*v[0]/(C_LIGHT*C_LIGHT))
F1(critical_density,1,3*v[0]*v[0]/(8*PI*G_CONST))
F1(hall_coefficient,2,1/(v[0]*v[1]))
F1(drift_velocity,4,v[1]*v[2]*v[3]!=0?v[0]/(v[1]*v[2]*v[3]):NAN)
F1(diode_current,4,v[3]>0?v[0]*(exp(E_CHARGE*v[1]/(v[2]*K_BOLTZMANN*v[3]))-1):NAN)
F1(semiconductor_conductivity,4,E_CHARGE*(v[0]*v[1]+v[2]*v[3]))
F1(bohr_debye,1,HBAR*v[0]/K_BOLTZMANN)
F1(radiation_luminosity,2,4*PI*v[0]*v[0]*SIGMA_SB*v[1]*v[1]*v[1]*v[1])
F1(inverse_square_flux,2,v[1]>0?v[0]/(4*PI*v[1]*v[1]):NAN)
F1(redshift,2,v[1]!=0?(v[0]-v[1])/v[1]:NAN)

/* Numerical methods and measurement */
F1(forward_difference,3,(v[2]!=0?(v[1]-v[0])/v[2]:NAN))
F1(central_difference,3,(v[2]!=0?(v[0]-v[1])/(2*v[2]):NAN))
F1(second_difference,4,(v[3]!=0?(v[0]-2*v[1]+v[2])/(v[3]*v[3]):NAN))
F1(euler_step,3,v[0]+v[1]*v[2])
F1(rk4_step,6,v[0]+v[1]*(v[2]+2*v[3]+2*v[4]+v[5])/6)
F1(absolute_error,2,fabs(v[0]-v[1]))
F1(relative_error,2,v[1]!=0?fabs(v[0]-v[1])/fabs(v[1]):NAN)
F1(percentage_error,2,v[1]!=0?100*fabs(v[0]-v[1])/fabs(v[1]):NAN)
F1(standard_error,2,v[1]>0?v[0]/sqrt(v[1]):NAN)
F1(gradient,4,v[2]!=v[0]?(v[3]-v[1])/(v[2]-v[0]):NAN)
F1(quadratic_discriminant,3,v[1]*v[1]-4*v[0]*v[2])

/* Array operations for formulae defined over collections. */
static int read_array(GSValue x,double **p,size_t *n) {
    if(x.type!=V_ARRAY)return 0;*n=A->array_count(x);
    if(*n==0||*n>1000000||*n>SIZE_MAX/sizeof(double))return 0;
    *p=(double*)malloc(*n*sizeof(double));if(!*p)return 0;
    for(size_t i=0;i<*n;i++){GSValue q=A->array_get(x,i);if(q.type!=V_NUMBER||!isfinite(A->number_value(q))){free(*p);*p=NULL;return 0;}(*p)[i]=A->number_value(q);}
    return 1;
}
static GSValue array_result(double *p,size_t n){GSValue r=A->array();for(size_t i=0;i<n;i++){if(!isfinite(p[i]))return A->null();A->array_push(&r,A->number(p[i]));}return r;}
static GSValue series_resistance(GSValue*a,size_t n){double*p=NULL;size_t z=0;if(n<1||!read_array(a[0],&p,&z))return A->null();double s=0;for(size_t i=0;i<z;i++)s+=p[i];free(p);return N(s);}
static GSValue parallel_resistance(GSValue*a,size_t n){double*p=NULL;size_t z=0;if(n<1||!read_array(a[0],&p,&z))return A->null();double s=0;for(size_t i=0;i<z;i++){if(p[i]==0){free(p);return A->number(0);}s+=1/p[i];}free(p);return s>0?N(1/s):A->null();}
static GSValue parallel_capacitance(GSValue*a,size_t n){double*p=NULL;size_t z=0;if(n<1||!read_array(a[0],&p,&z))return A->null();double s=0;for(size_t i=0;i<z;i++)s+=p[i];free(p);return N(s);}
static GSValue series_capacitance(GSValue*a,size_t n){double*p=NULL;size_t z=0;if(n<1||!read_array(a[0],&p,&z))return A->null();double s=0;for(size_t i=0;i<z;i++){if(p[i]<=0){free(p);return A->null();}s+=1/p[i];}free(p);return s>0?N(1/s):A->null();}
static GSValue mean_value(GSValue*a,size_t n){double*p=NULL;size_t z=0;if(n<1||!read_array(a[0],&p,&z))return A->null();double s=0;for(size_t i=0;i<z;i++)s+=p[i];free(p);return N(s/z);}
static GSValue variance_value(GSValue*a,size_t n){double*p=NULL;size_t z=0;if(n<1||!read_array(a[0],&p,&z))return A->null();double m=0,m2=0;for(size_t i=0;i<z;i++){double d=p[i]-m;m+=d/(i+1);m2+=d*(p[i]-m);}free(p);return N(m2/z);}
static GSValue sample_variance(GSValue*a,size_t n){double*p=NULL;size_t z=0;if(n<1||!read_array(a[0],&p,&z)||z<2){free(p);return A->null();}double m=0,m2=0;for(size_t i=0;i<z;i++){double d=p[i]-m;m+=d/(i+1);m2+=d*(p[i]-m);}free(p);return N(m2/(z-1));}
static GSValue standard_deviation(GSValue*a,size_t n){GSValue x=variance_value(a,n);return x.type==V_NUMBER?N(sqrt(A->number_value(x))):A->null();}
static GSValue array_sum(GSValue*a,size_t n){double*p=NULL;size_t z=0;if(n<1||!read_array(a[0],&p,&z))return A->null();double s=0;for(size_t i=0;i<z;i++)s+=p[i];free(p);return N(s);}

/* Function registry: existing public names remain available; added names use
 * SI quantities and arguments in the order shown in the formula catalogue. */
GSValue greenServeFE_module_init(const GSNativeAPI*a) {
    if(!a||a->abi_version!=GSFE_MODULE_ABI_VERSION)return (GSValue){0};
    A=a;GSValue m=A->object();
#define R(k,f) A->object_set(&m,k,A->native(f))
R("info",info);R("constants",constants);R("properties",constants);R("formulas",catalog);R("formula_catalog",catalog);R("laws",catalog);
R("velocity",velocity);R("acceleration",acceleration);R("displacement",displacement);R("final_velocity",finalv);
R("force",force);R("weight_force",weight_force);R("friction_force",friction_force);R("momentum",momentum);R("impulse",impulse);R("kinetic_energy",kinetic);R("potential_energy",potential);
R("work",work);R("power",power);R("pressure",pressure);R("density",density);R("hydrostatic_pressure",hydro);
R("buoyant_force",buoyancy);R("centripetal_force",centripetal);R("spring_force",spring);R("spring_energy",spring_energy);
R("heat",heat);R("latent_heat",latent);R("efficiency_percent",efficiency);R("wave_speed",wave);
R("thermal_expansion_length",thermal);R("carnot_efficiency_percent",carnot);R("frequency",frequency);R("celsius_to_kelvin",celsius_to_kelvin);R("celsius_to_fahrenheit",celsius_to_fahrenheit);R("fahrenheit_to_celsius",fahrenheit_to_celsius);R("heat_engine_efficiency_percent",heat_engine_efficiency);
R("pendulum_period",pendulum);R("gravitational_force",gravitation);R("orbital_speed",orbital);R("escape_speed",escape);
R("ideal_gas_pressure",idealgas);R("doppler_frequency",doppler);R("reynolds_number",reynolds);
R("projectile_range",projectile_range);R("projectile_max_height",projectile_height);R("projectile_flight_time",projectile_time);
R("angular_velocity",angular_velocity);R("angular_acceleration",angular_acceleration);R("torque",torque);
R("rotational_kinetic_energy",rotational_energy);R("angular_momentum",angular_momentum);
R("stress",stress);R("strain",strain);R("young_modulus",young_modulus);R("bulk_modulus",bulk_modulus);
R("orbital_period",orbital_period);R("kepler_period",kepler_period);R("gravitational_field_strength",gravitational_field);R("gravitational_potential",gravitational_potential);R("gravitational_potential_energy",gravitational_potential_energy);R("centripetal_force_exact",centripetal_exact);R("spring_period",spring_period);R("shm_displacement",shm_displacement);
R("shm_velocity",shm_velocity);R("shm_acceleration",shm_acceleration);
R("pascal_hydraulic_force",pascal_force);R("continuity_velocity",continuity_speed);R("bernoulli_pressure",bernoulli_pressure);
R("torricelli_speed",torricelli);R("poiseuille_flow",poisseuille);R("stokes_drag",stokes);
R("surface_tension",surface_tension);R("liquid_drop_pressure",drop_pressure);R("soap_bubble_pressure",bubble_pressure);
R("area_expansion",area_expansion);R("volume_expansion",volume_expansion);R("specific_heat_capacity",specific_heat);
R("heat_capacity",heat_capacity);R("thermal_conduction_power",conduction);R("ideal_gas_density",gas_density);
R("rms_molecular_speed",rms_speed);R("mean_molecular_kinetic_energy",molecular_ke);R("adiabatic_pressure",adiabatic_pressure);
R("boltzmann_entropy",entropy_boltzmann);R("gibbs_free_energy",gibbs);R("sound_speed_ideal_gas",sound_speed);
R("wave_number",wave_number);R("sound_level_db",sound_level);R("beat_frequency",beat);
R("string_harmonic_frequency",string_harmonic);R("closed_pipe_harmonic_frequency",closed_pipe_harmonic);
R("refractive_index",refractive_index);R("snell_refracted_angle",snell_angle);R("critical_angle",critical_angle);
R("apparent_depth",apparent_depth);R("optical_path_length",optical_path);R("lens_power",lens_power);
R("lens_maker_focal_length",lens_focal);R("magnification",magnification);R("young_slit_spacing",young_slit);
R("single_slit_minimum_angle",single_slit_angle);R("diffraction_grating_angle",grating_angle);
R("rayleigh_resolution_angle",rayleigh);R("malus_intensity",malus);R("brewster_angle",brewster);
R("electric_charge",charge);R("electrical_energy",electrical_energy);R("coulomb_force",coulomb);R("point_electric_field",point_electric_field);
R("point_electric_potential",point_potential);R("electric_potential",electric_potential);R("electric_flux",electric_flux);
R("ohm_voltage",ohm_voltage);R("resistance",resistance);R("electric_power",electric_power);
R("capacitance",capacitance);R("parallel_plate_capacitance",plate_capacitance);
R("dielectric_capacitance",dielectric_capacitance);R("capacitor_energy",capacitor_energy);R("rc_time_constant",rc_time);
R("rc_charging_charge",rc_charge);R("rc_discharging_charge",rc_discharge);
R("magnetic_force_charge",magnetic_charge_force);R("magnetic_force_wire",magnetic_wire_force);
R("long_wire_magnetic_field",wire_field);R("solenoid_magnetic_field",solenoid_field);
R("magnetic_flux",magnetic_flux);R("magnetic_dipole_moment",magnetic_dipole);R("coil_torque",coil_torque);
R("motional_emf",motional_emf);R("inductor_energy",inductor_energy);R("rl_time_constant",rl_time);
R("transformer_secondary_voltage",transformer_voltage);R("transformer_secondary_current",transformer_current);
R("ac_rms_value",ac_rms);R("inductive_reactance",inductive_reactance);R("capacitive_reactance",capacitive_reactance);
R("impedance",impedance);R("ac_average_power",ac_power);R("rlc_resonance_frequency",rlc_resonance);
R("electromagnetic_wave_speed",em_wave_speed);R("electromagnetic_energy_density",em_energy_density);
R("radiation_pressure",radiation_pressure);R("lorentz_factor",lorentz_factor);R("time_dilation",time_dilation);
R("length_contraction",length_contraction);R("relativistic_momentum",relativistic_momentum);
R("rest_energy",rest_energy);R("relativistic_total_energy",relativistic_energy);R("relativistic_velocity_addition",velocity_addition);
R("photon_energy",photon_energy);R("photon_momentum",photon_momentum);R("de_broglie_wavelength",de_broglie);
R("photoelectric_max_kinetic_energy",photoelectric_ke);R("photoelectric_stopping_voltage",stopping_voltage);
R("compton_wavelength_shift",compton_shift);R("uncertainty_product",uncertainty_product);
R("quantum_oscillator_energy",quantum_oscillator);R("tunneling_kappa",tunnel_kappa);R("tunneling_probability_approx",tunnel_probability);
R("bohr_orbit_radius",bohr_orbit);R("bohr_energy_level_ev",bohr_energy);R("rydberg_wavelength",rydberg_wavelength);
R("radioactive_remaining",decay);R("radioactive_activity",activity);R("radioactive_half_life",half_life);
R("radioactive_mean_lifetime",mean_lifetime);R("nuclear_mass_energy",nuclear_energy);
R("stefan_boltzmann_power",stefan);R("net_radiation_power",net_radiation);R("wien_peak_wavelength",wien);
R("hubble_velocity",hubble);R("schwarzschild_radius",schwarzschild);R("critical_density",critical_density);
R("hall_coefficient",hall_coefficient);R("hall_voltage",hall_voltage);R("drift_velocity",drift_velocity);R("bragg_spacing",bragg_spacing);R("electric_resistivity",electric_resistivity);R("diode_current",diode_current);
R("semiconductor_conductivity",semiconductor_conductivity);R("debye_temperature",bohr_debye);
R("stellar_luminosity",radiation_luminosity);R("inverse_square_flux",inverse_square_flux);R("redshift",redshift);
R("forward_difference",forward_difference);R("central_difference",central_difference);R("second_difference",second_difference);
R("euler_step",euler_step);R("runge_kutta4_step",rk4_step);R("absolute_error",absolute_error);
R("relative_error",relative_error);R("percentage_error",percentage_error);R("standard_error",standard_error);
R("gradient",gradient);R("quadratic_discriminant",quadratic_discriminant);
R("series_resistance",series_resistance);R("parallel_resistance",parallel_resistance);
R("series_capacitance",series_capacitance);R("parallel_capacitance",parallel_capacitance);
R("mean",mean_value);R("population_variance",variance_value);R("sample_variance",sample_variance);
R("standard_deviation",standard_deviation);R("sum",array_sum);
#undef R
    return m;
}
